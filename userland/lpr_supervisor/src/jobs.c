#include "../../sessiond/include/transport.h"
#include "policy.h"
#include "jobs.h"
#include "exec.h"
#include "fifo.h"
#include "unix.h"
#include "sysv_shm.h"
#include "session_credentials.h"
#include "terminal.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

struct worker {
    int tid, port;
    struct credentials *credentials;
};

struct process {
    struct process *next;
    int pid, parent, group, sid, threads;
    struct worker *workers;
    lprs_shm_attachment_t *shm;
    bool leader_exited;
    char *image, *pending_image;
    unsigned image_size, pending_size, received;
    int image_id;
    struct credentials *credentials;
    struct exec_plan *pending_exec;
    struct inherited_file *inherited;
    unsigned mask;
    int task, port;
    int alarm, death; /* 未作成は 0、作成後は FD + 1。 */
    bool execed, stopped, exited, subreaper, adopted;
    unsigned child_flags;
    int status;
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
    if (p->death) {
        pacha_sys_fd_close(p->death - 1);
    }

    clear_workers(p);
    release_files(p->inherited);
    discard_exec(p->pending_exec);
    release_credentials(p->credentials);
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
 * プロセスの通知端を共有し、要求だけはスレッドの専用端で識別する。 */
#define WORKER_KEY (UINT64_C(1) << 62)
enum { THREAD_ID_BITS = 31 };

static uint64_t worker_key(int pid, int tid)
{
    return WORKER_KEY | ((uint64_t)pid << THREAD_ID_BITS) | (unsigned)tid;
}

static int add_thread(struct jobs *j, struct process *p, struct credentials *caller,
                      struct ipc_inbox *box)
{
    const struct pacha_message *m = &box->delivery.message;
    if (m->count != 1 || m->rights[0] != LPRS_PORT_RIGHTS) {
        return -EINVAL;
    }

    if (j->last_pid == INT32_MAX) {
        return -EAGAIN;
    }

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

static struct process *find(struct jobs *j, int pid)
{
    for (struct process *p = j->head; p; p = p->next) {
        if (p->pid == pid) {
            return p;
        }
    }
    return NULL;
}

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
    p->next = j->head;
    j->head = p;
    j->last_pid = p->pid;
    return 0;
}

int jobs_start(struct jobs *j, int set, int task, int requests, bool terminal, bool has_files,
               struct credentials *initial)
{
    *j = (struct jobs){.set = set, .terminal = -1, .has_files = has_files};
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
        j->terminal_sid = init->sid;
        j->terminal_uid = initial->ids->user.fs;
        j->terminal_gid = initial->ids->group.fs;
        j->terminal_mode = 0620;
        rc = terminal_bind(j);
        if (!rc) {
            rc = watch(j->set, j->terminal, TERMINAL_EVENT, false);
        }
    }
    return rc;
}

static uint64_t bit(int sig)
{
    return UINT64_C(1) << (sig - 1);
}

static int death_event(struct process *p, struct pacha_message *reply);

static int register_child(struct jobs *j, struct process *parent, struct credentials *caller,
                          struct lprs_request request, struct ipc_inbox *box,
                          struct pacha_message *response)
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
    uint64_t blocked = (uint32_t)request.target | ((uint64_t)(uint32_t)request.value << 32);
    *p = (struct process){
        .credentials = retain_credentials(caller),
        .mask = parent->mask,
        .pid = j->last_pid + 1,
        .parent = parent->pid,
        .group = parent->group,
        .sid = parent->sid,
        .task = m->fd[0],
        .port = m->fd[1],
        .blocked = blocked & ~(bit(SIGKILL) | bit(SIGSTOP)),
        .child_flags = parent->child_flags,
        .caught = parent->caught,
        .ignored = parent->ignored,
    };
    p->threads = 1;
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

static bool group_exists(struct jobs *j, int sid, int group)
{
    for (struct process *p = j->head; p; p = p->next) {
        if (p->sid == sid && p->group == group && !p->exited) {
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
    if (!p || p->exited || (p != caller && p->parent != caller->pid)) {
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
    if (p && p->port >= 0) {
        ipc_notify(p->port, reason);
    }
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
        p->interrupts |= bit(sig);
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
        if (!caller) {
            match = p->sid == j->terminal_sid && p->group == j->foreground;
        } else if (target == -1) {
            match = p != caller && p->pid != 1;
        } else if (!target) {
            match = p->group == caller->group;
        } else {
            match = target > 0 ? p->pid == target : -p->group == target;
        }
        if (!match) {
            continue;
        }
        if (caller && caller != p && !(sig == SIGCONT && p->sid == caller->sid) &&
            !can_signal(ids, p->credentials->ids)) {
            if (result) {
                result = -EPERM;
            }
            continue;
        }
        if (caller && caller != p) {
            int error = policy_check(ids->security.context, p->credentials->ids->security.context,
                                     "process", signal_permission(sig));
            if (error) {
                if (result) {
                    result = error;
                }
                continue;
            }
        }
        int rc = send_one(j, p, sig, caller ? caller->pid : 0);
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
    if (p->pid == j->terminal_sid) {
        signal_targets(j, NULL, NULL, 0, SIGHUP);
        j->terminal_sid = 0;
        j->foreground = 0;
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
    fifo_exit(j->fifos, p->pid);
    lprs_shm_release(&p->shm, p->pid);
    if (unix_exit(j->sockets, p->pid)) {
        for (struct process *other = j->head; other; other = other->next) {
            wake(other, UNIX_CHANGED);
        }
    }
    if (j->fifos->refs) {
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
    if (p->group == j->foreground) {
        return 0;
    }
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
            reply.effective = target->ids->caps.effective;
            reply.permitted = target->ids->caps.permitted;
            reply.inheritable = target->ids->caps.inheritable;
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
    if (r.op == LPRS_PROC_IDS) {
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
            if (p->image && memchr(p->image, 0, p->image_size)) {
                const char *slash = strrchr(p->image, '/');
                const char *name = slash ? slash + 1 : p->image;
                memcpy(info.name, name, strnlen(name, sizeof info.name - 1));
            }
        }
        ipc_message(&response, &info, sizeof info);
    }
    ipc_reply(box, &response);
}

static int control(struct jobs *j, struct process *p, struct credentials *caller,
                   struct lprs_request r, struct ipc_inbox *box, struct lprs_response *reply)
{
    if (r.op == LPRS_ALLOC_TID) {
        return add_thread(j, p, caller, box);
    }
    if (box->delivery.message.count) {
        return -EINVAL;
    }
    int a = r.target, b = r.value;
    bool tty = j->terminal >= 0 && p->sid == j->terminal_sid;
    if (tty && (r.op == LPRS_GETFG || r.op == LPRS_SETFG || r.op == LPRS_TTY_SID)) {
        int error = terminal_access(j, caller->ids, "ioctl");
        if (error) {
            return error;
        }
    }
    switch (r.op) {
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
        p->sid = p->group = p->pid;
        return p->sid;
    case LPRS_CTTY:
        if (!b && !tty) {
            return -ENXIO;
        }
        if (b && !can_open(caller->ids, j->terminal_uid, j->terminal_gid, j->terminal_mode, a)) {
            return -EACCES;
        }
        return terminal_access(j, caller->ids, "open");
    case LPRS_TTY_STAT:
    case LPRS_TTY_CHOWN:
    case LPRS_TTY_CHMOD:
        return terminal_metadata(j, caller->ids, r, reply);
    case LPRS_TTY_ATTACH: {
        int error = terminal_access(j, caller->ids, "ioctl");
        if (error) {
            return error;
        }
        if (p->pid != p->sid) {
            return -EPERM;
        }
        if (tty) {
            return 0;
        }
        /* 他のセッションから取得するには、明示的な指定と権限の両方が必要。 */
        if (j->terminal_sid && (a != 1 || !may_use_capability(caller->ids, LC_SYS_ADMIN))) {
            return -EPERM;
        }
        j->terminal_sid = p->sid;
        j->foreground = p->group;
        return 0;
    }
    case LPRS_TTY_SID:
        return tty ? p->sid : -ENOTTY;
    case LPRS_GETFG:
        return tty ? j->foreground : -ENOTTY;
    case LPRS_SETFG:
        if (!tty) {
            return -ENOTTY;
        }
        if (a < 0) {
            return -EINVAL;
        }
        if (!group_exists(j, p->sid, a)) {
            return -EPERM;
        }
        int rc = background_access(j, p, SIGTTOU);
        if (rc) {
            return rc;
        }
        j->foreground = a;
        for (struct process *other = j->head; other; other = other->next) {
            wake(other, TTY_CHANGED);
        }
        return 0;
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
    case LPRS_TTY_CONFIGURE:
    case LPRS_TTY_WRITE:
    case LPRS_READ:
        if (tty && p->group != j->foreground) {
            if (r.op == LPRS_TTY_WRITE) {
                int stop = terminal_stops_output();
                if (stop <= 0) {
                    return stop;
                }
            }
            int sig = r.op == LPRS_READ ? SIGTTIN : SIGTTOU;
            int error = background_access(j, p, sig);
            if (error) {
                return error;
            }
        }
        return p->interrupts ? -EINTR : 0;
    case LPRS_CHECK:
        if (a > 0 && a <= 64) {
            p->interrupts &= ~bit(a);
            return 0;
        }
        return p->interrupts ? -EINTR : 0;
    default:
        return -EINVAL;
    }
}

static void terminal_event(struct jobs *j)
{
    uint64_t bits;
    int rc = ipc_take(j->terminal, UINT64_MAX, 0, &bits);
    if (rc == PACHA_CLOSED) {
        pacha_sys_fd_close(j->terminal);
        j->terminal = -1;
        signal_targets(j, NULL, NULL, 0, SIGHUP);
        return;
    }
    if (rc) {
        return;
    }
    if (bits & 1) {
        for (struct process *p = j->head; p; p = p->next) {
            wake(p, TTY_CHANGED);
        }
    }
    const int signals[] = {SIGINT, SIGQUIT, SIGTSTP, SIGHUP, SIGWINCH};
    for (unsigned i = 0; i < sizeof signals / sizeof *signals; ++i) {
        if (bits & (UINT64_C(1) << signals[i])) {
            signal_targets(j, NULL, NULL, 0, signals[i]);
        }
    }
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
        .terminal = original->terminal,
        .exec_pid = process->pid,
        .exec_mask = process->mask,
        .signal_mask = process->blocked,
        .ignored_signals = process->ignored,
    };

    struct replacement next;
    int error = start_replacement(plan, &start, args_fd, &next);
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
    release_credentials(process->credentials);
    process->credentials = retain_credentials(plan->after);
    lprs_shm_release(&process->shm, process->pid);

    return 0;
}

/* 前景の終了を待つのは要求した LPR。Supervisor は転送を終えた時点で
 * イベントループに戻り、他のプロセスと端末の通知を処理し続ける。 */
static int forward_capsule(struct jobs *j, const struct file_credentials *ids,
                           struct pacha_message request)
{
    if (!j->control) {
        return -EPERM;
    }
    if (request.count != 2 || request.rights[0] != CAP_BUFFER_GRANT ||
        request.rights[1] != CAP_RESULT_GRANT) {
        return -EINVAL;
    }
    int error = policy_check(ids->security.context, "system_u:system_r:capsule_t", "fd", "use");
    if (error) {
        return error;
    }
    request.rights[1] = PACHA_R_WRITE;
    return ipc_send(CAP_CONTROL, &request) ? -EIO : 0;
}

void jobs_event(struct jobs *j, uint64_t key)
{
    if (key & ALARM_KEY) {
        alarm_event(j, (int)key);
        return;
    }

    if (key == TERMINAL_EVENT) {
        terminal_event(j);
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
        reply.result = rc ? -EMFILE : forward_capsule(j, ids, box.delivery.message);
        ipc_message(&response, &reply, sizeof reply);
        ipc_reply(&box, &response);
        ipc_release(&box);
        return;
    }
    if ((opcode & LPRS_TERMINAL) && size == sizeof(struct term_request) &&
        !box.delivery.message.count && box.delivery.reply >= 0) {
        struct term_request request;
        struct term_reply answer = {0};
        memcpy(&request, box.delivery.message.data, sizeof request);
        answer.result = rc ? -EMFILE : terminal_request(j, ids, &request, &answer);
        ipc_message(&response, &answer, sizeof answer);
        ipc_reply(&box, &response);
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
    if (!rc && opcode == LPRS_UNIX && size == sizeof(struct unix_request) &&
        box.delivery.reply >= 0) {
        if (unix_request(&j->sockets, p->pid, ids, p->mask, &box)) {
            for (struct process *other = j->head; other; other = other->next) {
                wake(other, UNIX_CHANGED);
            }
        }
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
                       worker || p->threads > 1, &box);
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
        change_credentials(slot, &p->mask, j->has_files, p->threads > 1, &box);
        ipc_release(&box);
        return;
    }
    if (box.delivery.reply >= 0 && (size == sizeof msg || size == sizeof msg.request)) {
        memcpy(&msg, box.delivery.message.data, size);
        int op = msg.request.op;
        if (rc) {
            reply.result = -ENOMEM;
        } else if ((op == LPRS_REGISTER || op == LPRS_REGISTER_PIDFD) &&
                   size == sizeof msg.request) {
            reply.result = register_child(j, p, *slot, msg.request, &box, &response);
        } else if (op == LPRS_PIDFD && !box.delivery.message.count) {
            reply.result = death_event(find(j, msg.request.target), &response);
        } else if (op == LPRS_TTY_LABEL && size == sizeof msg.request) {
            if (msg.request.value && p->sid != j->terminal_sid) {
                reply.result = -ENXIO;
            } else {
                reply.result = terminal_label(j, ids, msg.request, &box.delivery.message);
            }
        } else if (op == LPRS_GET_CAPS && !box.delivery.message.count) {
            query_caps(j, ids, msg.request.target, &box);
            ipc_release(&box);
            return;
        } else if ((op == LPRS_PROC_INFO || op == LPRS_PROC_READ || op == LPRS_PROC_IDS) &&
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
        } else if (size == sizeof msg.request) {
            reply.result = control(j, p, *slot, msg.request, &box, &reply);
        }
    }
    memcpy(response.data, &reply, sizeof reply);
    ipc_reply(&box, &response);
    ipc_release(&box);
}
