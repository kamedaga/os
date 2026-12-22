#define _GNU_SOURCE
#include "descriptors.h"
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <pacha/channel.h>

static int pid = 1;
static uint64_t child_user, child_kernel;
static registers child_context;
static _Alignas(16) char child_stack[32768];

/* clone時に子の専用接続も複製し、開始直後に親の呼出端を手放す。 */
static int supervisor = LPRS_PROCESS;
static struct pacha_pair child_port;

static int call_supervisor(struct pacha_message *msg, struct lprs_response *out)
{
    struct lprs_response reply = {.result = -EIO};
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};
    if (!ipc_call(supervisor, msg, limit, &box) && box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    ipc_release(&box);
    if (out) *out = reply;
    return reply.result;
}

int job_call(int op, int target, int value)
{
    struct lprs_request req = {op, target, value};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    return call_supervisor(&msg, NULL);
}

int consume_signal(uint64_t mask, int *sender)
{
    struct lprs_request req = {LPRS_CONSUME, (uint32_t)mask, mask >> 32};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    struct lprs_response reply;
    int sig = call_supervisor(&msg, &reply);
    if (sig > 0) *sender = reply.status;
    return sig;
}

static _Noreturn void child_start(int assigned)
{
    thread_after_fork();
    unlock_all();
    pid = assigned;
    child_user = child_kernel = 0;
    pacha_sys_fd_close(supervisor);
    pacha_sys_fd_close(child_port.second);
    supervisor = child_port.first;
    files_split(1);
    enter_linux(child_context);
}

static int register_child(int task)
{
    struct lprs_request req = {.op = LPRS_REGISTER};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    ipc_attach(&msg, task, LPRS_CHILD_RIGHTS);
    ipc_attach(&msg, child_port.second, LPRS_PORT_RIGHTS);
    return call_supervisor(&msg, NULL);
}

static int start_child(int task)
{
    struct pacha_system_info info;
    if (pacha_sys_system_info(&info) || !info.cpus || info.cpus > 64 * PACHA_BATCH) return -EAGAIN;
    uint64_t cpus[PACHA_BATCH];
    memset(cpus, 255, sizeof cpus);
    struct pacha_new_thread thread = {
        .create = {PACHA_NO_FD, 0, PACHA_R_START | PACHA_R_CONTEXT},
        .entry = (uintptr_t)child_start,
        .stack = (uintptr_t)child_stack + sizeof child_stack - 8,
        .affinity = {(uintptr_t)cpus, (info.cpus + 63) / 64}
    };
    int fd = pacha_sys_thread_create(task, thread);
    if (fd < 0) return -EAGAIN;
    int child = register_child(task);
    struct pacha_context_io set = {
        .write = 1, .context = {.rip = thread.entry, .rsp = thread.stack, .rdi = child,
                                .fs = (uintptr_t)__builtin_thread_pointer(), .rflags = 0x202}
    };
    registers out;
    int ok = child > 1 && !pacha_sys_thread_context(fd, set, &out) && !pacha_sys_thread_start(fd);
    pacha_sys_fd_close(fd);
    return ok ? child : -EAGAIN;
}

static long fork_task(registers *r)
{
    if (!single_thread()) return -EAGAIN;
    int rc = files_prepare();
    if (rc) return rc;
    if (ipc_pair(4, LPRS_CLIENT, LPRS_PORT_RIGHTS | PACHA_R_TRANSFER, &child_port)) {
        files_split(0);
        return -EMFILE;
    }
    child_context = *r;
    child_context.rax = 0;
    struct pacha_create create = {PACHA_NO_FD, 0, PACHA_R_SPAWN | PACHA_R_INSPECT |
        PACHA_R_TRANSFER | PACHA_R_WAIT | PACHA_R_CONTROL | PACHA_R_SIGNAL};
    struct capsule_task task = {pacha_sys_task_clone(PACHA_LIBC_SELF, create)};
    files_split(0);
    pacha_sys_fd_close(child_port.first);
    int child = task.task < 0 ? -EAGAIN : start_child(task.task);
    pacha_sys_fd_close(child_port.second);
    if (task.task >= 0) {
        if (child < 0) capsule_task_terminate(&task, 127);
        capsule_task_close(&task);
    }
    return child;
}

int job_port(void) { return supervisor; }

uint64_t monotonic_ns(void)
{
    struct pacha_time now;
    return pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &now) ? 0 : now.ns;
}

int job_wait(uint64_t notices, uint64_t deadline)
{
    uint64_t bits;
    if (deadline) runtime_unlock();
    int rc = ipc_take(supervisor, notices, deadline, &bits);
    if (deadline) runtime_lock();
    if (rc == PACHA_TIMEOUT || rc == PACHA_AGAIN) return -ETIMEDOUT;
    return rc ? -EIO : 0;
}

void job_clear(void) { job_wait(UINT64_MAX, 0); }
int job_interrupted(void) { return job_call(LPRS_CHECK, 0, 0); }

static struct timeval cpu_time(uint64_t ns)
{
    return (struct timeval){ns / 1000000000, (ns % 1000000000) / 1000};
}

static int open_pidfd(int target, unsigned flags)
{
    if (target <= 0 || flags & ~O_NONBLOCK) return -EINVAL;
    if (reserve_handles(3)) return -EMFILE;
    struct lprs_request req = {LPRS_PIDFD, target, 0};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply;
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    int rc = ipc_call(job_port(), &msg, limit, &box);
    if (rc || box.delivery.message.size != sizeof reply) rc = -EIO;
    else {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
        rc = reply.result;
        if (!rc) {
            if (box.delivery.message.count != 1) rc = -EPROTO;
            else {
                rc = install_stream(PIDFD, ipc_detach(&box, 0), flags | O_CLOEXEC | O_RDWR);
                if (rc >= 0) description_for(rc)->token = target;
            }
        }
    }
    ipc_release(&box);
    return rc;
}

static int interval_ns(struct timeval t, uint64_t *ns)
{
    if ((unsigned long)t.tv_usec >= 1000000) return -EINVAL;
    return to_ns((struct timespec){t.tv_sec, t.tv_usec * 1000}, ns);
}

static long interval_timer(registers *r)
{
    if (r->rax != SYS_alarm && r->rdi != ITIMER_REAL) return -EINVAL;
    struct lprs_alarm q = {.op = LPRS_ALARM, .set = r->rax != SYS_getitimer};
    struct itimerval *out = (void *)(q.set ? r->rdx : r->rsi);
    if (r->rax == SYS_alarm) {
        q.first = (unsigned)r->rdi * UINT64_C(1000000000);
        out = NULL;
    } else if (q.set && r->rsi) {
        struct itimerval *in = (void *)r->rsi;
        if (interval_ns(in->it_value, &q.first) || interval_ns(in->it_interval, &q.period))
            return -EINVAL;
    } else if (!q.set && !out) return -EFAULT;
    uint64_t now = monotonic_ns();
    if (q.first > UINT64_MAX - now) return -EINVAL;
    if (q.first) q.first += now;
    else q.period = 0;
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct lprs_response old;
    int rc = call_supervisor(&msg, &old);
    if (rc) return rc;
    uint64_t left = old.first > now ? old.first - now : 0;
    if (out) *out = (struct itimerval){.it_interval = cpu_time(old.period), .it_value = cpu_time(left)};
    if (r->rax == SYS_alarm) return left / 1000000000 + (left % 1000000000 != 0);
    return 0;
}

static long usage(int who, struct rusage *out)
{
    if (!out) return -EFAULT;
    uint64_t user, kernel;
    if (who == RUSAGE_CHILDREN) {
        user = child_user;
        kernel = child_kernel;
    } else if (who == RUSAGE_SELF) {
        struct pacha_task_info info;
        if (pacha_sys_task_inspect(PACHA_LIBC_SELF, &info)) return -EIO;
        user = info.user_ns;
        kernel = info.kernel_ns;
    } else if (who == RUSAGE_THREAD) {
        /* Thread 時計は合計のみを返す。 */
        struct pacha_time time;
        if (pacha_sys_time_read((struct pacha_value){PACHA_THREAD_CLOCK}, &time)) return -EIO;
        user = time.ns;
        kernel = 0;
    } else return -EINVAL;
    *out = (struct rusage){.ru_utime = cpu_time(user), .ru_stime = cpu_time(kernel)};
    return 0;
}

static long wait_child(int op, int who, int *status, int options, struct rusage *usage, unsigned *uid)
{
    struct lprs_request req = {op, who, options};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    for (;;) {
        /* 状態を読む前に古い通知を落とす。照会と待機の間の変化は端点に残る。 */
        job_clear();
        struct lprs_response reply;
        int rc = call_supervisor(&msg, &reply);
        if (rc > 0 && status) *status = reply.status;
        if (rc > 0 && uid) *uid = reply.uid;
        /* 終了を実際に回収した一度だけ加算する。WNOWAIT と停止通知は除く。 */
        if (rc > 0 && !(options & WNOWAIT) &&
            (WIFEXITED(reply.status) || WIFSIGNALED(reply.status))) {
            child_user += reply.user_ns;
            child_kernel += reply.kernel_ns;
        }
        if (rc > 0 && usage) {
            *usage = (struct rusage){
                .ru_utime = cpu_time(reply.user_ns), .ru_stime = cpu_time(reply.kernel_ns)
            };
        }
        if (rc || (options & WNOHANG)) return rc;
        if (job_interrupted()) return -EINTR;
        rc = job_wait(CHILD_CHANGED | SIGNAL_CHANGED, PACHA_FOREVER);
        if (rc) return rc;
    }
}

static long wait_id(int type, int id, siginfo_t *info, int options, struct rusage *usage)
{
    int events = WEXITED | WSTOPPED | WCONTINUED;
    if (!(options & events) || (options & ~(events | WNOHANG | WNOWAIT))) return -EINVAL;
    int nonblock = 0;
    if (type == 3) { /* P_PIDFD */
        struct description *s = description_for(id);
        if (!s || s->kind != PIDFD) return -EBADF;
        id = s->token;
        type = P_PID;
        nonblock = (s->state->flags & O_NONBLOCK) && !(options & WNOHANG);
        if (nonblock) options |= WNOHANG;
    }
    if (type == P_ALL) id = -1;
    else if (type == P_PGID) {
        if (id < 0) return -EINVAL;
    } else if (type != P_PID || id <= 0) return -EINVAL;
    int status = 0;
    unsigned uid = 0;
    int child = wait_child(type == P_PGID ? LPRS_WAIT_GROUP : LPRS_WAIT, id, &status, options, usage, &uid);
    if (child < 0) return child;
    if (!child && nonblock) return -EAGAIN;
    if (!info) return 0;
    memset(info, 0, sizeof *info);
    if (!child) return 0;
    info->si_pid = child;
    info->si_uid = uid;
    info->si_signo = SIGCHLD;
    if (WIFEXITED(status)) {
        info->si_code = CLD_EXITED;
        info->si_status = WEXITSTATUS(status);
    } else if (WIFSTOPPED(status)) {
        info->si_code = CLD_STOPPED;
        info->si_status = WSTOPSIG(status);
    } else if (WIFCONTINUED(status)) {
        info->si_code = CLD_CONTINUED;
        info->si_status = SIGCONT;
    } else {
        info->si_code = CLD_KILLED;
        info->si_status = WTERMSIG(status);
    }
    return 0;
}

static long vfork_task(registers *r)
{
    int child = fork_task(r);
    if (child < 0) return child;
    /* 子は別Taskで動作する。execの成立か終了まで親を再開しない。 */
    while (!job_call(LPRS_VFORK, child, 0))
        if (job_wait(CHILD_CHANGED, PACHA_FOREVER)) return -EIO;
    return child;
}

long process_call(registers *r)
{
    long a = r->rdi, b = r->rsi, c = r->rdx;
    if ((r->rax == SYS_execve || r->rax == SYS_execveat) && !single_thread()) return -EBUSY;
    switch (r->rax) {
    case SYS_exit_group: _Exit(a);
    case SYS_getitimer: case SYS_setitimer: case SYS_alarm: return interval_timer(r);
    case SYS_pidfd_open: return open_pidfd(a, b);
    case SYS_pidfd_send_signal: {
        struct description *s = description_for(a);
        if (!s || s->kind != PIDFD) return -EBADF;
        if (c || r->r10) return -EINVAL;
        return job_call(LPRS_KILL, s->token, b);
    }
    case SYS_getrusage: return usage(a, (void *)b);
    case SYS_getpid: return pid;
    case SYS_clone3: case SYS_set_robust_list: case SYS_get_robust_list:
    case SYS_exit: case SYS_gettid: case SYS_set_tid_address: return thread_call(r);
    case SYS_getppid: return job_call(LPRS_PARENT, 0, 0);
    case SYS_getpgrp: return job_call(LPRS_GETPGID, 0, 0);
    case SYS_getpgid: return job_call(LPRS_GETPGID, a, 0);
    case SYS_setpgid: return job_call(LPRS_SETPGID, a, b);
    case SYS_getsid: return job_call(LPRS_GETSID, a, 0);
    case SYS_setsid: return job_call(LPRS_SETSID, 0, 0);
    case SYS_prctl:
        if (a == PR_SET_CHILD_SUBREAPER) return job_call(LPRS_SUBREAPER, b, 0);
        if (a != PR_GET_CHILD_SUBREAPER) return -EINVAL;
        if (!b) return -EFAULT;
        *(int *)b = job_call(LPRS_GET_SUBREAPER, 0, 0);
        return 0;
    case SYS_fork: return fork_task(r);
    case SYS_vfork: return vfork_task(r);
    case SYS_clone:
        if (a & 0x10000) return thread_call(r);
        if (b) return -ENOSYS;
        if (a == SIGCHLD) return fork_task(r);
        if (a == (SIGCHLD | 0x4100)) return vfork_task(r);
        return -ENOSYS;
    case SYS_execve: return load_program(r, (void *)a, (void *)b, (void *)c);
    case SYS_execveat:
        if ((int)a != AT_FDCWD || r->r8) return -ENOSYS;
        return load_program(r, (void *)b, (void *)c, (void *)r->r10);
    case SYS_wait4:
        if (c & ~(WNOHANG | WUNTRACED | WCONTINUED)) return -EINVAL;
        a = (int)a;
        if (a == INT32_MIN) return -ESRCH;
        if (a == 0 || a < -1)
            return wait_child(LPRS_WAIT_GROUP, -a, (void *)b, c | WEXITED, (void *)r->r10, NULL);
        return wait_child(LPRS_WAIT, a, (void *)b, c | WEXITED, (void *)r->r10, NULL);
    case SYS_waitid: return wait_id(a, b, (void *)c, r->r10, (void *)r->r8);
    case SYS_tgkill:
        if (b != a) return -ESRCH;
        return job_call(LPRS_KILL, a, c);
    case SYS_kill: case SYS_tkill: return job_call(LPRS_KILL, a, b);
    default: return signal_call(r);
    }
}
int process_id(void) { return pid; }
