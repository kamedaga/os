#include "../../sessiond/include/transport.h"
#include "policy.h"
#include "jobs.h"
#include "exec.h"
#include "fifo.h"
#include "unix.h"
#include "sysv_shm.h"
#include "session_credentials.h"
#include "../../filed/include/filed/credential_memory.h"
#include "terminal.h"
#include "cgroup.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

struct worker {
    int tid, port;
    struct credentials *credentials;
    char comm[LPRS_COMM_BYTES];
};

struct process {
    struct process *next;
    int pid, parent, group, sid, threads;
    struct worker *workers;
    lprs_shm_attachment_t *shm;
    bool leader_exited, without_tty;
    char *image, *pending_image;
    char comm[LPRS_COMM_BYTES];
    unsigned image_size, pending_size, received;
    int image_id;
    struct credentials *credentials;
    struct credentials *fork_files;
    struct exec_plan *pending_exec;
    struct inherited_file *inherited;
    unsigned mask;
    int task, port;
    int alarm, death; /* 未作成は 0、作成後は FD + 1。 */
    bool execed, stopped, exited, subreaper, adopted;
    unsigned child_flags;
    int parent_death_signal;
    int status;
    uint64_t cgroup_id;
    int oom_score_adj, oom_score_adj_min;
    uint64_t user_ns, kernel_ns;
    uint64_t caught, ignored, blocked, pending, interrupts;
    int sender[64];
};

static void release_worker(struct worker *w)
{
    pacha_sys_fd_close(w->port);
    release_credentials(w->credentials);
}

/* リーダーの TID は PID と同じ。追加のスレッドだけを記録する。
 * fork は新しいリーダー一つから始まり、親の一覧は引き継がない。 */
static int worker_count(const struct process *p)
{
    return p->leader_exited ? p->threads : p->threads - 1;
}

static void clear_workers(struct process *p)
{
    for (int i = 0; i < worker_count(p); ++i) {
        release_worker(&p->workers[i]);
    }

    free(p->workers);
    p->workers = NULL;
    p->threads = 1;
    p->leader_exited = false;
}

static void free_process(struct process *p)
{
    if (p->exited) lprs_cgroup_leave(p->cgroup_id, 0);
    if (p->death) {
        pacha_sys_fd_close(p->death - 1);
    }

    clear_workers(p);
    release_files(p->inherited);
    discard_exec(p->pending_exec);
    release_credentials(p->credentials);
    release_credentials(p->fork_files);
    free(p->image);
    free(p->pending_image);
    free(p);
}

static struct worker *find_worker(struct process *p, int tid)
{
    for (int i = 0; i < worker_count(p); ++i) {
        if (p->workers[i].tid == tid) {
            return &p->workers[i];
        }
    }

    return NULL;
}

static int watch(int set, int fd, uint64_t key, bool exit)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD,
        .fd = fd,
        .conditions = exit ? PACHA_EXITED : PACHA_READABLE | PACHA_PEER_CLOSED,
        .flags = exit ? PACHA_ONESHOT : 0,
        .cookie = key,
    };
    return pacha_sys_wait_control(set, add);
}

/* PID と TID はどちらも再利用しない正の 31 ビット値。
 * 要求と待ち状態の変化通知は各スレッドの専用端を使う。 */
#define WORKER_KEY (UINT64_C(1) << 62)
enum { THREAD_ID_BITS = 31 };

static uint64_t worker_key(int pid, int tid)
{
    return WORKER_KEY | ((uint64_t)pid << THREAD_ID_BITS) | (unsigned)tid;
}

static int add_thread(struct jobs *j, struct process *p, struct credentials *caller,
                      struct ipc_inbox *box, const char *comm)
{
    const struct pacha_message *m = &box->delivery.message;
    if (m->count != 1 || m->rights[0] != LPRS_PORT_RIGHTS) {
        return -EINVAL;
    }

    if (j->last_pid == INT32_MAX) {
        return -EAGAIN;
    }

    /* 呼出元も workers 内にいることがあるので、再確保前に名前を退避する。 */
    char inherited[LPRS_COMM_BYTES];
    memcpy(inherited, comm, sizeof inherited);
    int n = worker_count(p);
    struct worker *workers = realloc(p->workers, (size_t)(n + 1) * sizeof *workers);
    if (!workers) {
        return -ENOMEM;
    }

    p->workers = workers;
    int tid = ++j->last_pid;
    uint64_t key = worker_key(p->pid, tid);
    if (watch(j->set, m->fd[0], key, false)) {
        return -EAGAIN;
    }

    workers[n].tid = tid;
    workers[n].port = ipc_detach(box, 0);
    workers[n].credentials = retain_credentials(caller);
    memcpy(workers[n].comm, inherited, sizeof inherited);
    ++p->threads;

    return tid;
}

static int remove_thread(struct process *p, int tid)
{
    if (p->threads <= 1) {
        return -ESRCH;
    }

    if (tid == p->pid && !p->leader_exited) {
        p->leader_exited = true;
        --p->threads;
        return 0;
    }

    int count = worker_count(p);
    for (int i = 0; i < count; ++i) {
        if (p->workers[i].tid != tid) {
            continue;
        }

        release_worker(&p->workers[i]);
        memmove(p->workers + i, p->workers + i + 1, (count - i - 1) * sizeof *p->workers);
        --p->threads;
        return 0;
    }

    return -ESRCH;
}

static int next_thread(const struct process *p, int after)
{
    if (!p) {
        return -ENOENT;
    }

    if (!p->leader_exited && p->pid > after) {
        return p->pid;
    }

    for (int i = 0; i < worker_count(p); ++i) {
        if (p->workers[i].tid > after) {
            return p->workers[i].tid;
        }
    }

    return 0;
}

void jobs_sync_names(struct jobs *j)
{
    if (!j->names) return;
    /* bind、作成、unlink の成功応答より先に公開する。close や終了では
     * ファイルシステム上の名前は消えない。各長さの照会は 1 語で完結する。 */
    uint64_t lengths[2] = {0};
    uint64_t bloom[8] = {0};
    if (j->fifos) {
        fifo_path_lengths(j->fifos, lengths);
        fifo_path_bloom(j->fifos, bloom);
    }
    if (j->sockets) {
        unix_path_lengths(j->sockets, lengths);
        unix_path_bloom(j->sockets, bloom);
    }
    uint32_t seq = j->names->path_bloom_seq;
    __atomic_store_n(&j->names->path_bloom_seq, seq + 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 8; ++i)
        __atomic_store_n(&j->names->path_bloom[i], bloom[i], __ATOMIC_RELAXED);
    __atomic_store_n(&j->names->path_bloom_seq, seq + 2u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 2; ++i)
        __atomic_store_n(&j->names->path_lengths[i], lengths[i], __ATOMIC_RELEASE);
    uint32_t active = !!(lengths[0] | lengths[1]);
    __atomic_store_n(&j->names->named_active, active, __ATOMIC_RELEASE);
}

static struct process *find(struct jobs *j, int pid)
{
    for (struct process *p = j->head; p; p = p->next) {
        if (p->pid == pid) {
            return p;
        }
    }
    return NULL;
}

#include "session_cgroup.h"

static int install(struct jobs *j, struct process *p)
{
    uint64_t key = PROCESS_BASE + 2ull * p->pid;
    int rc = watch(j->set, p->port, key, false);
    if (!rc && p->pid != 1) {
        rc = watch(j->set, p->task, key + 1, true);
    }
    if (rc) {
        return rc;
    }
    lprs_cgroup_join(p->cgroup_id);
    p->next = j->head;
    j->head = p;
    j->last_pid = p->pid;
    return 0;
}

int jobs_start(struct jobs *j, int set, int task, int requests, bool terminal, bool has_files,
               struct credentials *initial)
{
    *j = (struct jobs){.set = set, .has_files = has_files};
    j->fifos = calloc(1, sizeof *j->fifos);
    if (!j->fifos) {
        return PACHA_NO_MEMORY;
    }
    struct process *init = calloc(1, sizeof *init);
    if (!init) {
        return PACHA_NO_MEMORY;
    }
    init->pid = init->group = init->sid = 1;
    init->threads = 1;
    init->task = task;
    init->credentials = retain_credentials(initial);
    init->mask = 0022;
    init->port = requests;
    int rc = install(j, init);
    if (!rc && terminal) {
        for (int i = 0; i < LPRS_VT_COUNT; ++i)
            j->consoles[i].mode = 0600;
        rc = pty_initial(j, initial->ids);
    }
    return rc;
}

static uint64_t bit(int sig)
{
    return UINT64_C(1) << (sig - 1);
}

static int death_event(struct process *p, struct pacha_message *reply);

/* POSIX レコードロックの所有者は FileD の登録単位。親の登録で一時的に
 * dup してから閉じると親のロックを解除するため、複製前に子の登録を用意する。 */
static int prepare_fork_files(struct process *p, const struct credentials *caller)
{
    struct credentials *copy = fork_credentials(caller);
    if (!copy) return -ENOMEM;
    int port = file_connection(copy);
    if (port < 0) {
        release_credentials(copy);
        return port;
    }
    p->fork_files = copy;
    return port;
}

static int register_child(struct jobs *j, struct process *parent, struct credentials *caller,
                          struct lprs_request request, struct ipc_inbox *box,
                          struct pacha_message *response, const char *comm)
{
    struct pacha_message *m = &box->delivery.message;
    if (m->count != 2 || m->rights[0] != LPRS_CHILD_RIGHTS ||
        m->rights[1] != LPRS_PORT_RIGHTS) {
        return -EINVAL;
    }
    struct pacha_task_info info;
    if (pacha_sys_task_inspect(m->fd[0], &info) || info.state != PACHA_LIVE) {
        return -ESRCH;
    }
    if (j->last_pid == INT32_MAX) {
        return -EAGAIN;
    }
    struct process *p = calloc(1, sizeof *p);
    if (!p) {
        return -ENOMEM;
    }
    if (j->has_files) {
        struct credentials *copy = parent->fork_files;
        /* fork_credentials は不変の snapshot を共有する。途中の unshare も検出する。 */
        if (!copy || copy->snapshot != caller->snapshot) {
            free(p);
            return -EPERM;
        }
        caller = copy;
    }
    uint64_t blocked = (uint32_t)request.target | ((uint64_t)(uint32_t)request.value << 32);
    *p = (struct process){
        .credentials = retain_credentials(caller),
        .cgroup_id = parent->cgroup_id,
        .oom_score_adj = parent->oom_score_adj,
        .oom_score_adj_min = parent->oom_score_adj_min,
        .mask = parent->mask,
        .pid = j->last_pid + 1,
        .parent = parent->pid,
        .group = parent->group,
        .sid = parent->sid,
        .without_tty = parent->without_tty,
        .task = m->fd[0],
        .port = m->fd[1],
        .blocked = blocked & ~(bit(SIGKILL) | bit(SIGSTOP)),
        .child_flags = parent->child_flags,
        .caught = parent->caught,
        .ignored = parent->ignored,
    };
    p->threads = 1;
    memcpy(p->comm, comm, sizeof p->comm);
    if (parent->image_size) {
        p->image = malloc(parent->image_size);
        if (!p->image) {
            free_process(p);
            return -ENOMEM;
        }
        p->image_size = parent->image_size;
        memcpy(p->image, parent->image, p->image_size);
    }
    /* 終了通知の確保に失敗した子をプロセス表に公開しない。 */
    if (request.op == LPRS_REGISTER_PIDFD) {
        int error = death_event(p, response);
        if (error) {
            free_process(p);
            return error;
        }
    }

    if (fifo_inherit(j->fifos, parent->pid, p->pid) ||
        unix_inherit(j->sockets, parent->pid, p->pid) ||
        lprs_shm_inherit(&p->shm, parent->shm) || install(j, p)) {
        response->count = 0;
        lprs_shm_release(&p->shm, p->pid);
        unix_exit(j->sockets, p->pid);
        fifo_exit(j->fifos, p->pid);
        free_process(p);
        return -EAGAIN;
    }
    ipc_detach(box, 0);
    ipc_detach(box, 1);
    return p->pid;
}

/* パイプラインの先頭が先に終了しても、親の wait まではグループに
 * 所属する。後続の setpgid とシェルの tcsetpgrp が同じ PGID を使う。 */
static bool group_exists(struct jobs *j, int sid, int group)
{
    for (struct process *p = j->head; p; p = p->next) {
        if (p->sid == sid && p->group == group) {
            return true;
        }
    }
    return false;
}

static int set_group(struct jobs *j, struct process *caller, int pid, int group)
{
    if (group < 0) {
        return -EINVAL;
    }
    struct process *p = pid ? find(j, pid) : caller;
    if (!p || (p != caller && p->parent != caller->pid)) {
        return -ESRCH;
    }
    if (p != caller && p->execed) {
        return -EACCES;
    }
    if (p->sid != caller->sid || p->sid == p->pid) {
        return -EPERM;
    }
    if (!group) {
        group = p->pid;
    }
    if (group != p->pid && !group_exists(j, p->sid, group)) {
        return -EPERM;
    }
    p->group = group;
    return 0;
}

static int send_one(struct jobs *, struct process *, int sig, int sender);

static void wake(struct process *p, unsigned reason)
{
    if (p && !p->exited && p->port >= 0) {
        ipc_notify(p->port, reason);
        /* poll の直前に他のスレッドが通知を取り出しても、待機中のスレッドが
         * それぞれ自分の監視対象を再検査できるようにする。 */
        for (int i = 0; i < worker_count(p); ++i)
            ipc_notify(p->workers[i].port, reason);
    }
}

void jobs_wake_unix(struct jobs *j, int pid)
{
    if (pid) {
        wake(find(j, pid), UNIX_CHANGED);
        return;
    }
    for (struct process *p = j->head; p; p = p->next)
        wake(p, UNIX_CHANGED);
}

static void notify_cgroups(struct jobs *j)
{
    if (!j->names || j->names->cgroup_generation == lprs_cgroup_generation) return;
    __atomic_store_n(&j->names->cgroup_generation, lprs_cgroup_generation, __ATOMIC_RELEASE);
    for (struct process *other = j->head; other; other = other->next)
        wake(other, CGROUP_CHANGED);
}

static void notify_parent(struct jobs *j, struct process *p)
{
    struct process *parent = find(j, p->parent);
    wake(parent, CHILD_CHANGED);
    if (!p->exited && parent && (parent->child_flags & SA_NOCLDSTOP)) {
        return;
    }
    if (parent && !parent->exited && ((parent->caught | parent->blocked) & bit(SIGCHLD))) {
        send_one(j, parent, SIGCHLD, p->pid);
    }
}

static void set_interrupts(struct jobs *j, struct process *p, uint64_t next)
{
    bool had = p->interrupts != 0;
    bool has = next != 0;
    p->interrupts = next;
    if (j && j->names && had != has) {
        if (has) {
            __atomic_fetch_add(&j->names->interrupt_state, 2, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_sub(&j->names->interrupt_state, 2, __ATOMIC_RELEASE);
        }
    }
}

/* 停止はTask全体に適用し、実際に状態が変化した場合だけwaitに公開する。 */
static int send_one(struct jobs *j, struct process *p, int sig, int sender)
{
    if (!sig) {
        return 0;
    }
    uint64_t stops = bit(SIGSTOP) | bit(SIGTTIN) | bit(SIGTTOU) | bit(SIGTSTP);
    if (sig == SIGCONT) {
        p->pending &= ~stops;
    }
    if (bit(sig) & stops) {
        p->pending &= ~bit(SIGCONT);
    }
    if (sig == SIGCONT && p->stopped) {
        if (pacha_sys_task_control(p->task, (struct pacha_control){PACHA_RESUME, 0})) {
            return -ESRCH;
        }
        p->stopped = false;
        wake(p, TTY_CHANGED);
        p->status = 0xffff;
        notify_parent(j, p);
    }
    if (p->ignored & bit(sig)) {
        return 0;
    }
    if (p->blocked & bit(sig)) {
        /* 同じ標準シグナルの再送は最初の送信者を上書きしない。 */
        if (!(p->pending & bit(sig))) {
            p->sender[sig - 1] = sender;
        }
        p->pending |= bit(sig);
        wake(p, SIGNAL_CHANGED);
        return 0;
    }
    if (p->caught & bit(sig)) {
        if (pacha_sys_task_signal(p->task, (struct pacha_signal){sig, sender})) {
            return -EAGAIN;
        }
        set_interrupts(j, p, p->interrupts | bit(sig));
        wake(p, SIGNAL_CHANGED);
        return 0;
    }
    switch (sig) {
    case SIGCHLD:
    case SIGCONT:
    case SIGWINCH:
    case SIGURG:
        return 0;
    case SIGSTOP:
    case SIGTSTP:
    case SIGTTIN:
    case SIGTTOU:
        if (p->stopped) {
            return 0;
        }
        if (pacha_sys_task_control(p->task, (struct pacha_control){PACHA_STOP, 0})) {
            return -ESRCH;
        }
        p->stopped = true;
        p->status = (sig << 8) | 0x7f;
        notify_parent(j, p);
        return 0;
    default:
        return pacha_sys_task_control(p->task, (struct pacha_control){PACHA_TERMINATE, -sig})
                   ? -ESRCH
                   : 0;
    }
}

static const char *signal_permission(int sig)
{
    switch (sig) {
    case 0: return "signull";
    case SIGCHLD: return "sigchld";
    case SIGKILL: return "sigkill";
    case SIGSTOP: return "sigstop";
    default: return "signal";
    }
}

void tty_signal_group(struct jobs *j, const struct terminal *tty, int sig)
{
    for (struct process *p = j->head; p; p = p->next) {
        if (!p->exited && !p->without_tty &&
            p->sid == tty->sid && p->group == tty->foreground) {
            send_one(j, p, sig, 0);
        }
    }
}

void tty_changed(struct jobs *j)
{
    /* SCM_RIGHTS で別セッションに渡された FD も待機できる。
     * 入出力可能かどうかは受信側が自分の記述で再確認する。 */
    for (struct process *p = j->head; p; p = p->next) {
        wake(p, TTY_CHANGED);
    }
}

static int signal_targets(struct jobs *j, struct process *caller,
                          const struct file_credentials *ids, int target, int sig)
{
    if ((unsigned)sig > 64) {
        return -EINVAL;
    }
    int result = -ESRCH;
    for (struct process *p = j->head; p; p = p->next) {
        if (p->exited) {
            continue;
        }
        bool match;
        if (target == -1) {
            match = p != caller && p->pid != 1;
        } else if (!target) {
            match = p->group == caller->group;
        } else {
            match = target > 0 ? p->pid == target : -p->group == target;
        }
        if (!match) {
            continue;
        }
        if (caller != p && !(sig == SIGCONT && p->sid == caller->sid) &&
            !can_signal(ids, p->credentials->ids)) {
            if (result) {
                result = -EPERM;
            }
            continue;
        }
        if (caller != p) {
            int error = policy_check(ids->security.context, p->credentials->ids->security.context,
                                     "process", signal_permission(sig));
            if (error) {
                if (result) {
                    result = error;
                }
                continue;
            }
        }
        int rc = send_one(j, p, sig, caller->pid);
        if (result) {
            result = rc;
        }
    }
    return result;
}

/* 同じセッションで別グループにいる親だけが、停止したジョブを
 * 前景へ戻せる。PID 1 が直接起動した子と引き取った子を区別する。 */
static bool orphaned(struct jobs *j, int group)
{
    for (struct process *p = j->head; p; p = p->next) {
        if (p->exited || p->group != group || (p->adopted && p->parent == 1)) {
            continue;
        }
        struct process *parent = find(j, p->parent);
        if (parent && !parent->exited && parent->sid == p->sid && parent->group != group) {
            return false;
        }
    }
    return true;
}

static void resume_orphan(struct jobs *j, struct process *child)
{
    if (!orphaned(j, child->group)) {
        return;
    }
    for (struct process *p = j->head; p; p = p->next) {
        if (p->group != child->group || !p->stopped || p->exited) {
            continue;
        }
        signal_targets(j, child, child->credentials->ids, 0, SIGHUP);
        signal_targets(j, child, child->credentials->ids, 0, SIGCONT);
        return;
    }
}

static void exited(struct jobs *j, struct process *p)
{
    struct pacha_task_info info;
    if (p->exited || pacha_sys_task_inspect(p->task, &info) || info.state != PACHA_FINISHED) {
        return;
    }
    p->exited = true;
    lprs_cgroup_live(lprs_cgroup_find(p->cgroup_id), -1);
    notify_cgroups(j);
    struct terminal *tty = pty_controlling(j, p->pid);
    if (tty) {
        tty_hangup(j, tty);
    }
    release_files(p->inherited);
    p->inherited = NULL;
    discard_exec(p->pending_exec);
    p->pending_exec = NULL;
    if (p->alarm) {
        pacha_sys_fd_close(p->alarm - 1);
        p->alarm = 0;
    }
    if (p->death) {
        uint64_t one = 1;
        struct pacha_range data = {(uintptr_t)&one, sizeof one};
        pacha_sys_io_write(p->death - 1, (struct pacha_list){(uintptr_t)&data, 1});
    }
    clear_workers(p);
    p->user_ns = info.user_ns;
    p->kernel_ns = info.kernel_ns;
    set_interrupts(j, p, 0);
    bool fifo_removed = fifo_exit(j->fifos, p->pid);
    lprs_shm_release(&p->shm, p->pid);
    unix_exit_wake(j, p->pid);
    if (fifo_removed && j->fifos->refs) {
        for (struct process *other = j->head; other; other = other->next) {
            wake(other, FIFO_CHANGED);
        }
    }
    p->status = info.result < 0 ? (-(unsigned)info.result & 127) : (info.result & 255) << 8;
    pacha_sys_fd_close(p->task);
    if (p->port >= 0) {
        pacha_sys_fd_close(p->port);
    }
    p->task = p->port = -1;
    /* 親が回収される前に祖先を辿る。すでにゾンビの子も新しい親へ通知する。 */
    struct process *adopter = find(j, p->parent);
    while (adopter && adopter->pid != 1 && !adopter->subreaper) {
        adopter = find(j, adopter->parent);
    }
    for (struct process *child = j->head; child; child = child->next) {
        if (child->parent != p->pid) {
            continue;
        }
        child->parent = adopter ? adopter->pid : 1;
        child->adopted = true;
        if (!child->exited && child->parent_death_signal)
            send_one(j, child, child->parent_death_signal, p->pid);
        if (child->sid == p->sid && child->group != p->group) {
            resume_orphan(j, child);
        }
        if (child->exited || child->stopped) {
            notify_parent(j, child);
        }
    }
    notify_parent(j, p);
    struct process *parent = find(j, p->parent);
    if (parent && ((parent->ignored & bit(SIGCHLD)) || (parent->child_flags & SA_NOCLDWAIT))) {
        struct process **link = &j->head;
        while (*link != p) {
            link = &(*link)->next;
        }
        *link = p->next;
        free_process(p);
    }
}

static int collect(struct jobs *j, struct process *caller, struct lprs_request r,
                   struct lprs_response *reply)
{
    int options = r.value;
    int result = -ECHILD;
    for (struct process **link = &j->head; *link; link = &(*link)->next) {
        struct process *p = *link;
        if (p->parent != caller->pid) {
            continue;
        }
        if (r.op == LPRS_WAIT_GROUP) {
            int group = r.target ? r.target : caller->group;
            if (p->group != group) {
                continue;
            }
        } else if (r.target != -1 && r.target != p->pid) {
            continue;
        }
        result = 0;
        if (p->exited && !(options & WEXITED)) {
            continue;
        }
        if (!p->exited) {
            if (!p->status || !(options & (p->stopped ? WUNTRACED : WCONTINUED))) {
                continue;
            }
        }
        result = p->pid;
        reply->status = p->status;
        reply->uid = p->credentials->ids->user.real;
        reply->user_ns = p->user_ns;
        reply->kernel_ns = p->kernel_ns;
        if (options & WNOWAIT) {
            break;
        }
        p->status = 0;
        if (p->exited) {
            *link = p->next;
            free_process(p);
        }
        break;
    }
    return result;
}

static int background_access(struct jobs *j, struct process *p, int sig)
{
    if ((p->ignored | p->blocked) & bit(sig)) {
        return sig == SIGTTIN ? -EIO : 0;
    }
    if (orphaned(j, p->group)) {
        return -EIO;
    }
    int rc = signal_targets(j, p, p->credentials->ids, 0, sig);
    if (rc) {
        return rc;
    }
    return p->stopped ? -EAGAIN : -EINTR;
}

/* パスと argv は一つの単位で公開する。転送中は旧イメージを返し、
 * 途中で終了したときは未完成のデータをプロセスと一緒に解放する。 */
static int publish(struct process *p, const struct lprs_path *msg)
{
    unsigned offset = msg->request.target, size = msg->request.value;
    if (size > LPRS_IMAGE_TEXT || offset >= size) {
        return -EINVAL;
    }
    if (!offset) {
        char *next = realloc(p->pending_image, size);
        if (!next) {
            return -ENOMEM;
        }
        p->pending_image = next;
        p->pending_size = size;
        p->received = 0;
    }

    if (size != p->pending_size || offset != p->received) {
        return -EINVAL;
    }
    size_t count = size - offset;
    if (count > sizeof msg->path) {
        count = sizeof msg->path;
    }
    memcpy(p->pending_image + offset, msg->path, count);
    p->received += count;
    if (p->received == size) {
        if (p->pending_image[size - 1]) {
            return -EINVAL;
        }
        free(p->image);
        p->image = p->pending_image;
        p->image_size = size;
        /* exec は comm を実行名に戻す。以降の改名は exe と cmdline に影響しない。 */
        const char *slash = strrchr(p->image, '/');
        const char *name = slash ? slash + 1 : p->image;
        memset(p->comm, 0, sizeof p->comm);
        memcpy(p->comm, name, strnlen(name, sizeof p->comm - 1));
        p->pending_image = NULL;
        p->pending_size = 0;
        p->image_id = p->image_id == INT32_MAX ? 1 : p->image_id + 1;
    }

    return 0;
}

static struct credentials *thread_credentials(struct process *p, int tid)
{
    if (!p) {
        return NULL;
    }
    if (!tid || tid == p->pid) {
        return p->credentials;
    }
    struct worker *worker = find_worker(p, tid);
    return worker ? worker->credentials : NULL;
}

static void query_caps(struct jobs *jobs, const struct file_credentials *caller,
                       int tid, struct ipc_inbox *box)
{
    struct lprs_cap_result reply = {.result = -ESRCH};
    for (struct process *p = jobs->head; p; p = p->next) {
        struct credentials *target = thread_credentials(p, tid);
        if (!target || tid <= 0) {
            continue;
        }

        reply.result = policy_check(caller->security.context, target->ids->security.context,
                                    "process", "getcap");
        if (!reply.result) {
            const struct linux_caps *caps = target->snapshot->userns
                ? &target->snapshot->local_caps : &target->ids->caps;
            reply.effective = caps->effective;
            reply.permitted = caps->permitted;
            reply.inheritable = caps->inheritable;
        }
        break;
    }

    struct pacha_message response;
    ipc_message(&response, &reply, sizeof reply);
    ipc_reply(box, &response);
}

static void process_query(struct jobs *j, struct process *source,
                          const struct file_credentials *caller,
                          struct lprs_request r, struct ipc_inbox *box)
{
    struct process *p = find(j, r.target);
    struct pacha_message response;
    if (r.op == LPRS_PIDFD_INFO) {
        struct lprs_pidfd_info info = {.pid = -ESRCH};
        if (p) {
            const struct file_credentials *ids = p->credentials->ids;
            int rc = p == source ? 0 : policy_check(caller->security.context,
                                                     ids->security.context, "process", "getattr");
            if (rc) info.pid = rc;
            else info = (struct lprs_pidfd_info){
                .pid = p->pid, .parent = p->parent, .exited = p->exited, .status = p->status,
                .cgroup_inode = (p->cgroup_id + 1) * 8, .user = ids->user, .group = ids->group,
            };
        }
        ipc_message(&response, &info, sizeof info);
    } else if (r.op == LPRS_PROC_IDS) {
        struct credentials *ids = thread_credentials(p, r.value);
        if (ids && p != source) {
            int error = policy_check(caller->security.context, ids->ids->security.context,
                                     "process", "getattr");
            if (error) {
                struct lprs_identity denied = {.result = error};
                ipc_message(&response, &denied, sizeof denied);
                ipc_reply(box, &response);
                return;
            }
        }
        query_credentials(ids, box);
        return;
    } else if (r.op == LPRS_PROC_READ) {
        struct lprs_path text = {0};
        int count = -ENOENT;
        if (p && !may_use_capability(caller, LC_SYS_PTRACE) &&
            caller->user.fs != p->credentials->ids->user.real) {
            count = -EACCES;
        } else if (p) {
            text.request.target = p->image_id;
            unsigned offset = r.value;
            unsigned left = offset < p->image_size ? p->image_size - offset : 0;
            count = left < sizeof text.path ? left : sizeof text.path;
            if (count) {
                memcpy(text.path, p->image + offset, count);
            }
        }

        text.request.value = count;
        ipc_message(&response, &text, sizeof text);
    } else {
        struct lprs_proc info = {.pid = -ENOENT};
        if (p) {
            struct pacha_task_info usage = {0};
            if (!p->exited) {
                pacha_sys_task_inspect(p->task, &usage);
            }
            info = (struct lprs_proc){
                .pid = p->pid,
                .parent = p->parent,
                .group = p->group,
                .sid = p->sid,
                .threads = p->threads,
                .state = p->exited    ? 'Z'
                         : p->stopped ? 'T'
                                      : 'R',
                .uid = p->credentials->ids->user.real,
                .gid = p->credentials->ids->group.real,
                .user_ns = p->exited ? p->user_ns : usage.user_ns,
                .kernel_ns = p->exited ? p->kernel_ns : usage.kernel_ns,
            };
            if (!r.value || r.value == p->pid) {
                memcpy(info.name, p->comm, sizeof info.name);
            } else {
                struct worker *thread = find_worker(p, r.value);
                if (!thread) info.pid = -ENOENT;
                else memcpy(info.name, thread->comm, sizeof info.name);
            }
        }
        ipc_message(&response, &info, sizeof info);
    }
    ipc_reply(box, &response);
}

static int set_hostname(struct jobs *j, const struct file_credentials *ids, unsigned len,
                        const struct pacha_message *msg)
{
    if (!may_use_capability(ids, LC_SYS_ADMIN)) return -EPERM;
    if (!j->names) return -EIO;
    if (len >= sizeof j->names->hostname || msg->count != 1) return -EINVAL;
    char *page = (void *)file_map_window(msg->fd[0], 4096);
    if (!page) return -EFAULT;
    char name[65] = {0};
    memcpy(name, page, len);
    file_unmap_window(page, 4096);
    /* 書き手は Supervisor だけ。偶数の世代が読み取り可能な状態を示す。 */
    __atomic_add_fetch(&j->names->hostname_seq, 1, __ATOMIC_ACQ_REL);
    memcpy(j->names->hostname, name, sizeof name);
    __atomic_add_fetch(&j->names->hostname_seq, 1, __ATOMIC_RELEASE);
    for (struct process *other = j->head; other; other = other->next)
        wake(other, HOSTNAME_CHANGED);
    return 0;
}

static int control(struct jobs *j, struct process *p, struct credentials *caller,
                   struct lprs_request r, struct ipc_inbox *box, struct lprs_response *reply)
{
    if (r.op == LPRS_SETHOSTNAME)
        return set_hostname(j, caller->ids, r.value, &box->delivery.message);
    if (box->delivery.message.count) {
        return -EINVAL;
    }
    int a = r.target, b = r.value;
    switch (r.op) {
    case LPRS_USER_MAP: {
        const struct process *target = find(j, a);
        if (!target) return -ESRCH;
        int error = policy_check(caller->ids->security.context, target->credentials->ids->security.context,
                                 "process", "getattr");
        if (error) return error;
        return user_map(caller, target->credentials, b);
    }
    case LPRS_MOUNT_CHANGED:
        if (!may_use_capability(caller->ids, LC_SYS_ADMIN)) return -EPERM;
        if (!j->names) return -EIO;
        __atomic_add_fetch(&j->names->mount_generation, 1, __ATOMIC_RELEASE);
        for (struct process *other = j->head; other; other = other->next)
            wake(other, MOUNT_CHANGED);
        return 0;
    case LPRS_OOM_GET:
    case LPRS_OOM_SET: {
        struct process *target = find(j, a);
        if (!target) return -ESRCH;
        const struct file_credentials *ids = target->credentials->ids;
        if (target != p) {
            int error = policy_check(caller->ids->security.context, ids->security.context,
                                     "process", r.op == LPRS_OOM_SET ? "setsched" : "getattr");
            if (error) return error;
        }
        if (r.op == LPRS_OOM_GET) {
            reply->status = target->oom_score_adj;
            return 0;
        }
        if (b < -1000 || b > 1000) return -EINVAL;
        if (caller->ids->user.fs != ids->user.effective &&
            !may_use_capability(caller->ids, LC_DAC_OVERRIDE)) return -EACCES;
        bool privileged = may_use_capability(caller->ids, LC_SYS_RESOURCE);
        if (!privileged && b < target->oom_score_adj_min) return -EACCES;
        target->oom_score_adj = b;
        if (privileged) target->oom_score_adj_min = b;
        return 0;
    }
    case LPRS_RAISE_LIMIT:
        return may_use_capability(caller->ids, LC_SYS_RESOURCE) ? 0 : -EPERM;
    case LPRS_THREAD_EXIT:
        return remove_thread(p, a);
    case LPRS_THREAD_NEXT:
        return next_thread(find(j, a), b);
    case LPRS_PROC_NEXT: {
        int next = 0;
        for (struct process *it = j->head; it; it = it->next) {
            if (it->pid > a && (!next || it->pid < next)) {
                next = it->pid;
            }
        }
        return next;
    }
    case LPRS_PARENT:
        return p->parent;
    case LPRS_SET_PDEATHSIG:
        if ((unsigned)a > 64) return -EINVAL;
        p->parent_death_signal = a;
        return 0;
    case LPRS_GET_PDEATHSIG:
        return p->parent_death_signal;
    case LPRS_SUBREAPER:
        p->subreaper = a != 0;
        return 0;
    case LPRS_GET_SUBREAPER:
        return p->subreaper;
    case LPRS_SET_ACTION_FLAGS:
        p->child_flags = a;
        return 0;
    case LPRS_VFORK: {
        struct process *child = find(j, a);
        return !child || child->parent != p->pid || child->execed || child->exited;
    }
    case LPRS_PENDING:
    case LPRS_CONSUME: {
        uint64_t selected = p->pending & (((uint64_t)(uint32_t)b << 32) | (uint32_t)a);
        if (!selected) {
            return 0;
        }
        int sig = __builtin_ctzll(selected) + 1;
        if (r.op == LPRS_CONSUME) {
            reply->status = p->sender[sig - 1];
            p->pending &= ~bit(sig);
        }
        return sig;
    }
    case LPRS_EXEC:
        lprs_shm_release(&p->shm, p->pid);
        p->caught = 0;
        p->child_flags = 0;
        p->execed = true;
        wake(find(j, p->parent), CHILD_CHANGED);
        return 0;
    case LPRS_MASK: {
        p->blocked =
            ((uint64_t)(uint32_t)b << 32 | (uint32_t)a) & ~(bit(SIGSTOP) | bit(SIGKILL));
        while (p->pending & ~p->blocked) {
            int sig = __builtin_ctzll(p->pending & ~p->blocked) + 1;
            int rc = send_one(j, p, sig, p->sender[sig - 1]);
            if (rc) {
                return rc;
            }
            p->pending &= ~bit(sig);
        }
        return 0;
    }
    case LPRS_GETPGID:
    case LPRS_GETSID: {
        struct process *other = a ? find(j, a) : p;
        if (!other) {
            return -ESRCH;
        }
        return r.op == LPRS_GETPGID ? other->group : other->sid;
    }
    case LPRS_SETPGID:
        return set_group(j, p, a, b);
    case LPRS_SETSID:
        if (group_exists(j, p->sid, p->pid)) {
            return -EPERM;
        }
        p->without_tty = false;
        p->sid = p->group = p->pid;
        return p->sid;
    case LPRS_KILL:
        return signal_targets(j, p, caller->ids, a, b);
    case LPRS_WAIT:
    case LPRS_WAIT_GROUP:
        return collect(j, p, r, reply);
    case LPRS_ACTION:
        if (a < 1 || a > 64 || a == SIGKILL || a == SIGSTOP) {
            return -EINVAL;
        }
        p->caught &= ~bit(a);
        p->ignored &= ~bit(a);
        if (b == 1) {
            p->ignored |= bit(a);
            p->pending &= ~bit(a);
        }
        if (b == 2) {
            p->caught |= bit(a);
        }
        return 0;
    case LPRS_CHECK:
        if (a > 0 && a <= 64) {
            set_interrupts(j, p, p->interrupts & ~bit(a));
            return 0;
        }
        return p->interrupts ? -EINTR : 0;
    default:
        return -EINVAL;
    }
}

/* 一つの SID が取得できる制御端末は一つ。TIOCNOTTY を行った
 * 非リーダーだけは、同じセッションに残ったまま制御端末から外れる。 */
static int attach_tty(struct jobs *j, struct process *p, struct terminal *tty,
                      const struct file_credentials *ids, bool steal)
{
    if (!pty_has_master(tty)) {
        return -EIO;
    }
    if (p->pid != p->sid) {
        return -EPERM;
    }
    if (p->sid == tty->sid) {
        return 0;
    }
    if (pty_controlling(j, p->sid)) {
        return -EPERM;
    }
    if (tty->sid && (!steal || !may_use_capability(ids, LC_SYS_ADMIN))) {
        return -EPERM;
    }
    tty->sid = p->sid;
    tty->foreground = p->group;
    p->without_tty = false;
    tty_changed(j);
    return 0;
}

static int tty_ioctl(struct jobs *j, struct process *p, struct tty_file *file,
                     const struct file_credentials *ids, const struct lprs_tty *r)
{
    struct terminal *tty = file->tty;
    int error = terminal_access(tty, ids, "ioctl");
    if (error) {
        return error;
    }
    if (r->op == LPRS_TTY_ATTACH) {
        if (file->master) {
            return -ENOTTY;
        }
        return attach_tty(j, p, tty, ids, r->target == 1);
    }

    bool controlling = !p->without_tty && p->sid == tty->sid;
    if (!controlling && !file->master) {
        return -ENOTTY;
    }
    switch (r->op) {
    case LPRS_TTY_DETACH:
        if (!controlling || file->master) {
            return -ENOTTY;
        }
        if (p->sid == p->pid) {
            tty_hangup(j, tty);
        } else {
            p->without_tty = true;
        }
        return 0;
    case LPRS_TTY_SID:
        return tty->sid ? tty->sid : -ENOTTY;
    case LPRS_GETFG:
        return tty->foreground;
    case LPRS_SETFG:
        if (!controlling) {
            return -ENOTTY;
        }
        if (r->target < 0) {
            return -EINVAL;
        }
        if (!group_exists(j, p->sid, r->target)) {
            return -EPERM;
        }
        if (p->group != tty->foreground) {
            error = background_access(j, p, SIGTTOU);
            if (error) {
                return error;
            }
        }
        tty->foreground = r->target;
        tty_changed(j);
        return 0;
    default:
        return -EINVAL;
    }
}

static int tty_control(struct jobs *j, struct process *p, const struct file_credentials *ids,
                       const struct lprs_tty *r, const struct pacha_message *msg,
                       struct lprs_response *reply, struct pacha_message *response)
{
    if (r->op != LPRS_TTY_LABEL && msg->count) {
        return -EINVAL;
    }
    int sid = p->without_tty ? 0 : p->sid;
    if (r->op == LPRS_PTY_NEXT) {
        return pty_next(j, r->target);
    }
    if (r->op == LPRS_PTY_OPEN) {
        int error = pty_open(j, ids, sid, r, reply, response);
        if (error) {
            return error;
        }
        if (r->number >= 0 && !(r->target & O_NOCTTY) && p->pid == p->sid) {
            struct terminal *tty = pty_path(j, sid, reply->status);
            if (tty && !tty->sid && !pty_controlling(j, sid)) {
                attach_tty(j, p, tty, ids, false);
            }
        }
        return 0;
    }

    struct tty_file *file = pty_file(j, r->key);
    bool by_key = r->key[0] || r->key[1];
    if (by_key && !file) {
        return -EBADF;
    }
    switch (r->op) {
    case LPRS_TTY_LABEL:
    case LPRS_TTY_STAT:
    case LPRS_TTY_ACCESS:
    case LPRS_TTY_CHMOD:
    case LPRS_TTY_CHOWN: {
        struct terminal *tty = by_key ? file->tty : pty_path(j, sid, r->number);
        /* 未使用の VT を stat するだけで PTY 枠を消費しない。 */
        struct terminal idle;
        if (!tty && !by_key && lprs_is_vt(r->number) && j->standard_tty && j->ptmx &&
            r->op != LPRS_TTY_LABEL) {
            struct vt_attributes *attr = &j->consoles[r->number - LPRS_VT_BASE - 1];
            idle = *j->standard_tty->tty;
            idle.uid = attr->uid;
            idle.gid = attr->gid;
            idle.mode = attr->mode;
            int rc = terminal_metadata(&idle, ids, r, reply);
            if (!rc) *attr = (struct vt_attributes){idle.uid, idle.gid, idle.mode};
            return rc;
        }
        if (!tty) {
            return r->number == LPRS_PTY_CTTY ? -ENXIO : -ENOENT;
        }
        if (r->op == LPRS_TTY_LABEL) {
            return terminal_label(tty, ids, r->target, msg);
        }
        return terminal_metadata(tty, ids, r, reply);
    }
    default:
        return file ? tty_ioctl(j, p, file, ids, r) : -ENOTTY;
    }
}

/* バックグラウンドからの read / 設定変更と、TOSTOP 有効時の write
 * だけにジョブ制御を適用する。master と制御端末でない slave は対象外。 */
static int tty_transfer(struct jobs *j, struct process *p, const struct file_credentials *ids,
                        const struct lprs_tty_io *r, struct term_reply *reply)
{
    struct tty_file *file = pty_file(j, r->key);
    if (!file) {
        return -EBADF;
    }
    unsigned op = r->operation & ~LPRS_TERMINAL;
    bool configure = op == TERM_IOCTL &&
        (r->command == TCSETS || r->command == TCSETSW ||
         r->command == TCSETSF || r->command == TIOCSWINSZ);

    if (op == TERM_READ || op == TERM_WRITE || configure) {
        struct terminal *tty = file->tty;
        bool controlling = !file->master && !p->without_tty && p->sid == tty->sid;
        if (controlling && p->group != tty->foreground) {
            int stop = op == TERM_WRITE ? terminal_stops_output(tty) : 1;
            if (stop < 0) {
                return stop;
            }
            if (stop) {
                int sig = op == TERM_READ ? SIGTTIN : SIGTTOU;
                int error = background_access(j, p, sig);
                if (error) {
                    return error;
                }
            }
        }
        if (p->interrupts) {
            return -EINTR;
        }
    }
    return terminal_request(file, ids, r, reply);
}

/* 端点へ渡すのは終了イベントの待機権だけ。PID の回収後も待機可能で、
 * Task の制御権やイベントの消費権を Linux 側へ渡さない。 */
static int death_event(struct process *p, struct pacha_message *reply)
{
    if (!p) {
        return -ESRCH;
    }
    if (!p->death) {
        struct pacha_event_create req = {.create = {LPRS_FACTORY, 0,
                                                    PACHA_R_WAIT | PACHA_R_WRITE | PACHA_R_DUP |
                                                        PACHA_R_TRANSFER | PACHA_R_INSPECT},
                                         .initial = p->exited,
                                         .mode = PACHA_EVENT_DRAIN};
        int fd = pacha_sys_io_event(req);
        if (fd < 0) {
            return -ENOMEM;
        }
        p->death = fd + 1;
    }
    return ipc_attach(reply, p->death - 1,
                      PACHA_R_WAIT | PACHA_R_DUP | PACHA_R_TRANSFER | PACHA_R_INSPECT)
               ? -EIO
               : 0;
}

#define ALARM_KEY (UINT64_C(1) << 63)

static int alarm_request(struct jobs *j, struct process *p, struct lprs_alarm q,
                         struct lprs_response *reply)
{
    if (!p->alarm && (!q.set || !q.first)) {
        return 0;
    }
    if (!p->alarm) {
        struct pacha_alloc alloc = {
            {LPRS_FACTORY, 0, PACHA_R_READ | PACHA_R_CONFIG | PACHA_R_INSPECT | PACHA_R_WAIT},
            PACHA_MONOTONIC};
        int fd = pacha_sys_time_timer(alloc);
        if (fd < 0) {
            return -ENOMEM;
        }
        struct pacha_watch_control add = {.operation = PACHA_WATCH_ADD,
                                          .fd = fd,
                                          .conditions = PACHA_READABLE,
                                          .cookie = ALARM_KEY | (unsigned)p->pid};
        if (pacha_sys_wait_control(j->set, add)) {
            pacha_sys_fd_close(fd);
            return -ENOMEM;
        }

        p->alarm = fd + 1;
    }

    struct pacha_timer old;
    int fd = p->alarm - 1;
    int rc = q.set ? pacha_sys_time_arm(fd, (struct pacha_timer){q.first, q.period}, &old)
                   : pacha_sys_time_query(fd, &old);
    if (rc) {
        return -EINVAL;
    }
    reply->first = old.first;
    reply->period = old.period;
    return 0;
}

static void alarm_event(struct jobs *j, int pid)
{
    struct process *p = find(j, pid);
    if (!p || p->exited || !p->alarm) {
        return;
    }
    uint64_t ticks;
    struct pacha_range data = {(uintptr_t)&ticks, sizeof ticks};
    struct pacha_list list = {(uintptr_t)&data, 1};
    /* 標準シグナルなので、まとめて消費した満了回数に対して配送は一度。 */
    if (pacha_sys_io_read(p->alarm - 1, list) == sizeof ticks) {
        send_one(j, p, SIGALRM, 0);
    }
}

/* 新しい要求端だけが新しい資格情報に結びつく。新 Task の最初の
 * 資格情報照会は、このイベントの処理が終わるまで受理されない。 */
static int replace_image(struct jobs *jobs, struct process *process, int args_fd,
                         struct credentials *caller)
{
    struct exec_plan *plan = process->pending_exec;
    if (!plan || !plan->after || plan->before != caller) {
        return -ESTALE;
    }

    const struct lprs_start *original = (const void *)LPRS_HEADER;
    struct lprs_start start = {
        .image_bytes = original->image_bytes,
        .control = original->control,
        .ptmx = original->ptmx,
        .terminal = original->terminal,
        .network = original->network,
        .gpu = original->gpu,
        .input = original->input,
        .exec_pid = process->pid,
        .exec_mask = process->mask,
        .signal_mask = process->blocked,
        .ignored_signals = process->ignored,
    };

    struct replacement next;
    int error = start_replacement(plan, &start, args_fd, jobs->names_fd, &next);
    if (error) {
        return error;
    }

    uint64_t key = PROCESS_BASE + 2ull * process->pid;
    error = watch(jobs->set, next.port, key, false);
    if (!error) {
        /* Task が交代しても PID 1 の終了結果は monitor が読み取る。 */
        uint64_t exit_key = process->pid == 1 ? INIT_EXIT : key + 1;
        error = watch(jobs->set, next.task, exit_key, true);
    }

    struct pacha_control terminate = {PACHA_TERMINATE, 0};
    if (!error) {
        error = pacha_sys_task_control(process->task, terminate);
    }

    if (error) {
        pacha_sys_task_control(next.task, terminate);
        pacha_sys_fd_close(next.task);
        pacha_sys_fd_close(next.port);
        return -EAGAIN;
    }

    pacha_sys_fd_close(process->port);
    pacha_sys_fd_close(process->task);

    release_files(process->inherited);
    process->inherited = plan->files;
    plan->files = NULL;

    process->port = next.port;
    process->task = next.task;
    if (process->pid == 1) {
        *jobs->init_task = next.task;
    }

    clear_workers(process);
    process->blocked = next.blocked;
    /* 資格情報が変わる exec を越えて親の終了通知を持ち込まない。 */
    const struct file_credentials *before = plan->before->ids;
    const struct file_credentials *after = plan->after->ids;
    if (before->user.effective != after->user.effective ||
        before->group.effective != after->group.effective ||
        strcmp(before->security.context, after->security.context) ||
        (!plan->app.attributes.nosuid &&
         ((plan->app.attributes.mode & 06000) || plan->app.attributes.has_caps)))
        process->parent_death_signal = 0;
    release_credentials(process->credentials);
    process->credentials = retain_credentials(plan->after);
    lprs_shm_release(&process->shm, process->pid);

    return 0;
}

/* 前景の終了を待つのは要求した LPR。Supervisor は転送を終えた時点で
 * イベントループに戻り、他のプロセスと端末の通知を処理し続ける。 */
static int forward_capsule(const struct jobs *j, const struct credentials *caller,
                           struct pacha_message request)
{
    if (request.count != 2 || request.rights[0] != CAP_BUFFER_GRANT ||
        request.rights[1] != CAP_RESULT_GRANT) {
        return -EINVAL;
    }

    /* 端点の有無は起動時に固定する。利用者とドメインは要求時に確定する。 */
    if (!j->control || caller->snapshot->userns) {
        return -EPERM;
    }
    const struct file_credentials *ids = caller->ids;
    int error = policy_capsule(ids);
    if (error) {
        return error;
    }

    /* 要求元が指定した件数を使わず、同じスレッドの資格情報と対で渡す。 */
    struct cap_command command;
    memcpy(&command, request.data, sizeof command);
    command.groups = ids->count;
    memcpy(request.data, &command, sizeof command);
    int completion = request.fd[1];
    request.count = 1;
    request.rights[0] = CAP_BUFFER_RIGHTS;
    if (ipc_attach(&request, caller->snapshot->memory, PACHA_R_READ) ||
        ipc_attach(&request, completion, PACHA_R_SEND)) {
        return -EIO;
    }
    int rc = ipc_send(CAP_CONTROL, &request);
    return rc == PACHA_AGAIN ? -EAGAIN : rc ? -EIO : 0;
}

void jobs_event(struct jobs *j, uint64_t key)
{
    if (key & ALARM_KEY) {
        alarm_event(j, (int)key);
        return;
    }

    if ((key & (WORKER_KEY | TTY_EVENT)) == TTY_EVENT) {
        pty_event(j, key);
        return;
    }

    bool worker = key & WORKER_KEY;
    int pid =
        worker ? (int)((key >> THREAD_ID_BITS) & INT32_MAX) : (int)((key - PROCESS_BASE) / 2);
    struct process *p = find(j, pid);
    if (!p || p->exited) {
        return;
    }

    if (!worker && (key & 1)) {
        exited(j, p);
        return;
    }

    struct worker *w = worker ? find_worker(p, key & INT32_MAX) : NULL;
    if (worker && !w) {
        return;
    }

    int port = w ? w->port : p->port;
    struct credentials **slot = w ? &w->credentials : &p->credentials;
    const struct file_credentials *ids = (*slot)->ids;
    struct pacha_table_info table;
    int rc = pacha_sys_fd_table((struct pacha_value){0}, &table);
    if (!rc && table.free < 2 * (1 + PACHA_IPC_FDS)) {
        rc = pacha_sys_fd_table((struct pacha_value){(uint64_t)table.capacity * 2}, &table);
    }

    struct ipc_inbox box = IPC_INBOX_INIT;
    int error =
        ipc_receive(port, (struct pacha_receive){PACHA_IPC_BYTES, PACHA_IPC_FDS, 0}, &box);
    if (error == PACHA_CLOSED) {
        if (w) {
            remove_thread(p, w->tid);
        } else {
            pacha_sys_fd_close(p->port);
            p->port = -1;
        }
    }

    if (error) {
        return;
    }

    struct lprs_path msg = {0};
    struct lprs_response reply = {.result = -EINVAL};
    struct pacha_message response;
    ipc_message(&response, &reply, sizeof reply);
    size_t size = box.delivery.message.size;
    int opcode = 0;
    if (size >= sizeof opcode) {
        memcpy(&opcode, box.delivery.message.data, sizeof opcode);
    }
    if (opcode == CAP_COMMAND && size == sizeof(struct cap_command) && box.delivery.reply >= 0) {
        reply.result = rc ? -EMFILE : forward_capsule(j, *slot, box.delivery.message);
        ipc_message(&response, &reply, sizeof reply);
        ipc_reply(&box, &response);
        ipc_release(&box);
        return;
    }
    if (opcode == LPRS_CGROUP && size == sizeof(struct lprs_cg) && box.delivery.reply >= 0) {
        struct lprs_cg request;
        memcpy(&request, box.delivery.message.data, sizeof request);
        request.result = rc ? -EMFILE : session_cgroup(j, p, ids, &request, &box.delivery.message);
        notify_cgroups(j);
        ipc_message(&response, &request, sizeof request);
        ipc_reply(&box, &response);
        ipc_release(&box);
        return;
    }
    if ((opcode & LPRS_TERMINAL) && size == sizeof(struct lprs_tty_io) &&
        !box.delivery.message.count && box.delivery.reply >= 0) {
        struct lprs_tty_io request;
        struct term_reply answer = {0};
        memcpy(&request, box.delivery.message.data, sizeof request);
        answer.result = rc ? -EMFILE : tty_transfer(j, p, ids, &request, &answer);
        ipc_message(&response, &answer, sizeof answer);
        ipc_reply(&box, &response);
        ipc_release(&box);
        return;
    }
    if (size == sizeof(struct lprs_tty) && box.delivery.reply >= 0 &&
        (opcode == LPRS_GETFG || opcode == LPRS_SETFG ||
         (opcode >= LPRS_TTY_LABEL && opcode <= LPRS_TTY_ATTACH) ||
         (opcode >= LPRS_PTY_OPEN && opcode <= LPRS_TTY_ACCESS))) {
        struct lprs_tty request;
        memcpy(&request, box.delivery.message.data, sizeof request);
        reply.result = rc ? -EMFILE : tty_control(j, p, ids, &request, &box.delivery.message,
                                                  &reply, &response);
        memcpy(response.data, &reply, sizeof reply);
        ipc_reply(&box, &response);
        if (response.count) {
            pacha_sys_fd_close(response.fd[0]);
        }
        ipc_release(&box);
        return;
    }
    if (!rc && opcode == LPRS_ALARM && size == sizeof(struct lprs_alarm) &&
        !box.delivery.message.count && box.delivery.reply >= 0) {
        struct lprs_alarm q;
        memcpy(&q, box.delivery.message.data, size);
        reply.result = alarm_request(j, p, q, &reply);
    }
    if (!rc && opcode == LPRS_SHM && size == sizeof(struct shm_query) &&
        !box.delivery.message.count && box.delivery.reply >= 0) {
        lprs_shm_caller_t caller = {.pid = p->pid,
                                    .uid = ids->user.effective,
                                    .gid = ids->group.effective,
                                    .ipc_owner = may_use_capability(ids, LC_IPC_OWNER),
                                    .admin = may_use_capability(ids, LC_SYS_ADMIN),
                                    .groups = ids->groups,
                                    .group_count = ids->count,
                                    .attachments = &p->shm};
        lprs_shm_dispatch(&caller, &box);
        ipc_release(&box);
        return;
    }
    if (opcode == LPRS_NET && box.delivery.reply >= 0) {
        network_forward(j->network, *slot, &box);
        ipc_release(&box);
        return;
    }
    if (!rc && opcode == LPRS_UNIX && size == sizeof(struct unix_request) &&
        box.delivery.reply >= 0) {
        unix_request(j, p->pid, ids, p->mask, &box);
        ipc_release(&box);
        return;
    }
    if (opcode == LPRS_STAGE_STREAM && size == sizeof(struct lprs_inherited) &&
        box.delivery.reply >= 0) {
        reply.result = rc ? -EMFILE : stage_stream(p->pending_exec, &box);
        ipc_message(&response, &reply, sizeof reply);
        ipc_reply(&box, &response);
        ipc_release(&box);
        return;
    }

    if (opcode == LPRS_TAKE_FILE && !worker && box.delivery.reply >= 0 &&
        size == sizeof(struct lprs_request) && !box.delivery.message.count) {
        take_file(&p->inherited, &box);
        ipc_release(&box);
        return;
    }

    if (opcode == LPRS_LOAD_IMAGE && size == sizeof(struct lprs_path) &&
        box.delivery.reply >= 0 && !box.delivery.message.count) {
        struct lprs_path input;
        memcpy(&input, box.delivery.message.data, sizeof input);
        if (!j->has_files) {
            reply.result = -EPERM;
            memcpy(response.data, &reply, sizeof reply);
            ipc_reply(&box, &response);
            ipc_release(&box);
            return;
        }
        if (!memchr(input.path, 0, sizeof input.path) || !input.path[0]) {
            reply.result = -EINVAL;
            memcpy(response.data, &reply, sizeof reply);
            ipc_reply(&box, &response);
            ipc_release(&box);
            return;
        }
        bool initial = !p->execed && p->pid == 1;
        load_image(&p->pending_exec, *slot, initial, input.request.target,
                   worker || p->threads > 1, &input, &box);
        ipc_release(&box);
        return;
    }

    if (size == sizeof(struct lprs_request) && box.delivery.reply >= 0 &&
        (opcode == LPRS_LOAD_IMAGE || opcode == LPRS_REPLACE_IMAGE ||
         opcode == LPRS_CANCEL_IMAGE)) {
        const struct pacha_message *input = &box.delivery.message;
        struct lprs_request request;
        memcpy(&request, input->data, sizeof request);

        if (!j->has_files) {
            reply.result = -EPERM;
        } else if (opcode == LPRS_CANCEL_IMAGE) {
            reply.result = 0;
        } else if (input->count != 1 || input->rights[0] != PACHA_R_READ) {
            reply.result = -EINVAL;
        } else if (opcode == LPRS_LOAD_IMAGE) {
            bool initial = !p->execed && p->pid == 1;
            load_image(&p->pending_exec, *slot, initial, request.target,
                       worker || p->threads > 1, NULL, &box);
            ipc_release(&box);
            return;
        } else {
            reply.result = replace_image(j, p, input->fd[0], *slot);
        }

        discard_exec(p->pending_exec);
        p->pending_exec = NULL;
        memcpy(response.data, &reply, sizeof reply);
        ipc_reply(&box, &response);
        ipc_release(&box);
        return;
    }

    if ((opcode == LPRS_CREDENTIALS || opcode == LPRS_SET_ATTRIBUTE) &&
        size == sizeof(struct lprs_change) &&
        box.delivery.reply >= 0) {
        discard_exec(p->pending_exec);
        p->pending_exec = NULL;
        struct file_ids user = ids->user, group = ids->group;
        change_credentials(slot, &p->mask, j->has_files, p->threads > 1, &box);
        const struct file_credentials *after = (*slot)->ids;
        if (user.effective != after->user.effective || user.fs != after->user.fs ||
            group.effective != after->group.effective || group.fs != after->group.fs)
            p->parent_death_signal = 0;
        ipc_release(&box);
        return;
    }
    if (box.delivery.reply >= 0 && (size == sizeof msg || size == sizeof msg.request)) {
        memcpy(&msg, box.delivery.message.data, size);
        int op = msg.request.op;
        char *comm = w ? w->comm : p->comm;
        if (rc) {
            reply.result = -ENOMEM;
        } else if (op == LPRS_ALLOC_TID && size == sizeof msg.request) {
            reply.result = add_thread(j, p, *slot, &box, comm);
        } else if (op == LPRS_SET_COMM && size == sizeof msg && !box.delivery.message.count) {
            /* 更新できるのは要求を受け取った端点のスレッドだけ。 */
            memset(comm, 0, LPRS_COMM_BYTES);
            memcpy(comm, msg.path, strnlen(msg.path, LPRS_COMM_BYTES - 1));
            reply.result = 0;
        } else if (op == LPRS_FORK_FILES && size == sizeof msg.request &&
                   !box.delivery.message.count) {
            release_credentials(p->fork_files);
            p->fork_files = NULL;
            int port = -1;
            reply.result = 0;
            if (j->has_files && !msg.request.target) {
                port = prepare_fork_files(p, *slot);
                if (port < 0) reply.result = port;
                else ipc_attach(&response, port, PACHA_R_CALL);
            }
            memcpy(response.data, &reply, sizeof reply);
            int error = ipc_reply(&box, &response);
            if (port >= 0) pacha_sys_fd_close(port);
            if (error) {
                release_credentials(p->fork_files);
                p->fork_files = NULL;
            }
            ipc_release(&box);
            return;
        } else if ((op == LPRS_REGISTER || op == LPRS_REGISTER_PIDFD) &&
                   size == sizeof msg.request) {
            reply.result = register_child(j, p, *slot, msg.request, &box, &response, comm);
            release_credentials(p->fork_files);
            p->fork_files = NULL;
        } else if (op == LPRS_PIDFD && !box.delivery.message.count) {
            reply.result = death_event(find(j, msg.request.target), &response);
        } else if (op == LPRS_GET_CAPS && !box.delivery.message.count) {
            query_caps(j, ids, msg.request.target, &box);
            ipc_release(&box);
            return;
        } else if ((op == LPRS_PROC_INFO || op == LPRS_PROC_READ || op == LPRS_PROC_IDS ||
                    op == LPRS_PIDFD_INFO) &&
                   !box.delivery.message.count) {
            process_query(j, p, ids, msg.request, &box);
            ipc_release(&box);
            return;
        } else if (op == LPRS_PROC_WRITE && size == sizeof msg && !box.delivery.message.count) {
            reply.result = publish(p, &msg);
        } else if (op >= LPRS_FIFO_CREATE && op <= LPRS_FIFO_CLOSE &&
                   !box.delivery.message.count) {
            reply.result = unix_named(j->sockets, ids, &msg, &reply);
            if (reply.result == -ENOENT) {
                reply.result =
                    fifo_request(j->fifos, p->pid, ids, p->mask, &msg, &response, &reply);
            }
            if (reply.result >= 0 && (op == LPRS_FIFO_OPEN || op == LPRS_FIFO_CLOSE)) {
                for (struct process *other = j->head; other; other = other->next) {
                    wake(other, FIFO_CHANGED);
                }
            }
            if (reply.result >= 0 && (op == LPRS_FIFO_CREATE || op == LPRS_FIFO_UNLINK))
                jobs_sync_names(j);
        } else if (size == sizeof msg.request) {
            reply.result = control(j, p, *slot, msg.request, &box, &reply);
        }
    }
    memcpy(response.data, &reply, sizeof reply);
    ipc_reply(&box, &response);
    ipc_release(&box);
}
