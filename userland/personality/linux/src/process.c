#define _GNU_SOURCE
#include "seccomp.h"
#include "descriptors.h"
#include "../../../filed/include/filed/wire.h"
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/times.h>
#include <unistd.h>
#include <pacha/channel.h>

static int pid = 1;
static uint64_t child_user, child_kernel;
static registers child_context;
static _Alignas(16) char child_stack[32768];

/* clone時に子の専用接続も複製し、開始直後に親の呼出端を手放す。 */
static int supervisor = LPRS_PROCESS;
static _Thread_local int worker_port = -1;
static struct pacha_pair child_port;

static int call_supervisor(struct pacha_message *msg, struct lprs_response *out)
{
    struct lprs_response reply = {.result = -EIO};
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};
    if (!ipc_call(job_port(), msg, limit, &box) && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }
    ipc_release(&box);
    if (out) {
        *out = reply;
    }
    return reply.result;
}

int set_session_hostname(const char *name, size_t length)
{
    if (length > 64) return -EINVAL;
    if (!guest_accessible(name, length, PACHA_VM_READ)) return -EFAULT;
    struct pacha_alloc alloc = {{-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) return -ENOMEM;
    char *page = (void *)file_map_window(fd, 4096);
    if (!page) {
        pacha_sys_fd_close(fd);
        return -ENOMEM;
    }
    if (length) memcpy(page, name, length);
    file_unmap_window(page, 4096);
    struct lprs_request req = {LPRS_SETHOSTNAME, 0, length};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    ipc_attach(&msg, fd, PACHA_R_READ | PACHA_R_WRITE);
    int rc = call_supervisor(&msg, NULL);
    pacha_sys_fd_close(fd);
    return rc;
}

int job_query(int op, int target, int value, struct lprs_response *reply)
{
    struct lprs_request req = {op, target, value};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    return call_supervisor(&msg, reply);
}

int job_call(int op, int target, int value)
{
    return job_query(op, target, value, NULL);
}

int consume_signal(uint64_t mask, int *sender)
{
    struct lprs_request req = {LPRS_CONSUME, (uint32_t)mask, mask >> 32};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    struct lprs_response reply;
    int sig = call_supervisor(&msg, &reply);
    if (sig > 0) {
        *sender = reply.status;
    }
    return sig;
}

static int child_files;

static int prepare_child_files(void)
{
    struct lprs_request request = {.op = LPRS_FORK_FILES};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    child_files = -1;
    if (!ipc_call(job_port(), &msg, limit, &box) && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
        if (!reply.result && box.delivery.message.count) child_files = ipc_detach(&box, 0);
    }
    ipc_release(&box);
    return reply.result;
}

static int *child_set_tid;
static int *child_clear_tid;

static _Noreturn void child_start(int assigned)
{
    if (__pacha_files_child()) _Exit(127);
    worker_port = -1;
    unlock_all();
    pid = assigned;
    child_user = child_kernel = 0;
    pacha_sys_fd_close(supervisor);
    pacha_sys_fd_close(child_port.second);
    supervisor = child_port.first;
    thread_after_fork();
    if (child_set_tid) {
        *child_set_tid = pid;
    }
    if (child_clear_tid) {
        registers set = {.rax = SYS_set_tid_address, .rdi = (uintptr_t)child_clear_tid};
        thread_call(&set);
    }
    files_split(1);
    credentials_fork_port(child_files);
    enter_linux(child_context);
}

static int register_child(int task, int pidfd)
{
    uint64_t blocked = signal_mask();
    struct lprs_request req = {
        .op = pidfd < 0 ? LPRS_REGISTER : LPRS_REGISTER_PIDFD,
        .target = (uint32_t)blocked,
        .value = (uint32_t)(blocked >> 32),
    };
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    ipc_attach(&msg, task, LPRS_CHILD_RIGHTS);
    ipc_attach(&msg, child_port.second, LPRS_PORT_RIGHTS);
    if (pidfd < 0) {
        return call_supervisor(&msg, NULL);
    }

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    if (!ipc_call(job_port(), &msg, limit, &box) && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }

    if (reply.result > 0) {
        if (box.delivery.message.count != 1) {
            reply.result = -EPROTO;
        } else {
            struct description *event = description_for(pidfd);
            event->handle = ipc_detach(&box, 0);
            event->token = reply.result;
        }
    }

    ipc_release(&box);
    return reply.result;
}

static int start_child(int task, int *pidfd)
{
    static uint32_t cached_cpus;
    if (!cached_cpus) {
        struct pacha_system_info info;
        if (pacha_sys_system_info(&info) || !info.cpus || info.cpus > 64 * PACHA_BATCH) {
            return -EAGAIN;
        }
        cached_cpus = info.cpus;
    }
    uint64_t cpus[PACHA_BATCH];
    memset(cpus, 255, sizeof cpus);
    struct pacha_new_thread thread = {
        .create = {PACHA_NO_FD, 0, PACHA_R_START | PACHA_R_CONTEXT},
        .entry = (uintptr_t)child_start,
        .stack = (uintptr_t)child_stack + sizeof child_stack - 8,
        .affinity = {(uintptr_t)cpus, (cached_cpus + 63) / 64}};
    int fd = pacha_sys_thread_create(task, thread);
    if (fd < 0) {
        return -EAGAIN;
    }
    /* 親だけが持つ FD を clone 後、子の開始前に確保する。 */
    int event = -1;
    if (pidfd) {
        event = install_stream(PIDFD, -1, O_CLOEXEC | O_RDWR);
        if (event < 0) {
            pacha_sys_fd_close(fd);
            return event;
        }
    }
    int child = register_child(task, event);
    struct pacha_context_io set = {.write = 1,
                                   .context = {.rip = thread.entry,
                                               .rsp = thread.stack,
                                               .rdi = child,
                                               .fs = (uintptr_t)__builtin_thread_pointer(),
                                               .rflags = 0x202}};
    registers out;
    int ok =
        child > 1 && !pacha_sys_thread_context(fd, set, &out) && !pacha_sys_thread_start(fd);
    pacha_sys_fd_close(fd);
    if (!ok) {
        if (event >= 0) {
            close_stream(event);
        }
        return child < 0 ? child : -EAGAIN;
    }
    if (pidfd) {
        *pidfd = event;
    }
    return child;
}

static long fork_with_tid(registers *r, int *set, int *clear, int *pidfd)
{
    child_set_tid = set;
    child_clear_tid = clear;

    int rc = prepare_child_files();
    if (rc) return rc;
    rc = files_prepare(child_files);
    if (rc) goto cancel;
    if (ipc_pair(4, LPRS_CLIENT, LPRS_PORT_RIGHTS | PACHA_R_TRANSFER, &child_port)) {
        files_split(0);
        rc = -EMFILE;
        goto cancel;
    }
    child_context = *r;
    child_context.rax = 0;
    struct pacha_create create = {PACHA_NO_FD, 0,
                                  PACHA_R_SPAWN | PACHA_R_INSPECT | PACHA_R_TRANSFER |
                                      PACHA_R_WAIT | PACHA_R_CONTROL | PACHA_R_SIGNAL};
    __pacha_files_before_clone();
    struct capsule_task task = {pacha_sys_task_clone(PACHA_LIBC_SELF, create)};
    __pacha_files_after_clone();
    files_split(0);
    pacha_sys_fd_close(child_port.first);
    int child = task.task < 0 ? -EAGAIN : start_child(task.task, pidfd);
    pacha_sys_fd_close(child_port.second);
    if (task.task >= 0) {
        if (child < 0) {
            capsule_task_terminate(&task, 127);
        }
        capsule_task_close(&task);
    }
    if (child > 0) {
        if (child_files >= 0) pacha_sys_fd_close(child_files);
        return child;
    }
    rc = child;
cancel:
    if (child_files >= 0) pacha_sys_fd_close(child_files);
    job_call(LPRS_FORK_FILES, 1, 0);
    return rc;
}

static long fork_task(registers *r)
{
    return fork_with_tid(r, NULL, NULL, NULL);
}

int job_port(void)
{
    return worker_port >= 0 ? worker_port : supervisor;
}

void thread_port(int port)
{
    worker_port = port;
}

int register_thread(int *port)
{
    if (reserve_handles(3)) {
        return -EAGAIN;
    }

    struct pacha_pair pair;
    int error =
        ipc_pair(1, LPRS_CLIENT | PACHA_R_DUP, LPRS_PORT_RIGHTS | PACHA_R_TRANSFER, &pair);
    if (error) {
        return -EAGAIN;
    }

    /* 別の Thread が fork しても、親の操作端は子に渡さない。 */
    struct pacha_dup options = {0, PACHA_NO_INHERIT, LPRS_CLIENT};
    int local = pacha_sys_fd_dup(pair.first, options);
    pacha_sys_fd_close(pair.first);
    if (local < 0) {
        pacha_sys_fd_close(pair.second);
        return -EAGAIN;
    }

    struct lprs_request req = {.op = LPRS_ALLOC_TID};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    ipc_attach(&msg, pair.second, LPRS_PORT_RIGHTS);

    int id = call_supervisor(&msg, NULL);
    pacha_sys_fd_close(pair.second);

    if (id < 0) {
        pacha_sys_fd_close(local);
    } else {
        *port = local;
    }

    return id;
}

uint64_t monotonic_ns(void)
{
    struct pacha_time now;
    return pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &now) ? 0 : now.ns;
}

int job_wait(uint64_t notices, uint64_t deadline)
{
    uint64_t bits;
    if (deadline) {
        runtime_unlock();
    }
    int rc = ipc_take(job_port(), notices, deadline, &bits);
    if (deadline) {
        runtime_lock();
    }
    if (rc == PACHA_TIMEOUT || rc == PACHA_AGAIN) {
        return -ETIMEDOUT;
    }
    return rc ? -EIO : 0;
}

void job_clear(void)
{
    job_wait(UINT64_MAX, 0);
    monitor_cgroups();
}
int job_interrupted(void)
{
    if (lpr_interrupts_clear()) {
        return 0;
    }
    return job_call(LPRS_CHECK, 0, 0);
}

static struct timeval cpu_time(uint64_t ns)
{
    return (struct timeval){ns / 1000000000, (ns % 1000000000) / 1000};
}

int open_pidfd(int target, unsigned flags)
{
    if (target <= 0 || flags & ~O_NONBLOCK) {
        return -EINVAL;
    }
    if (reserve_handles(3)) {
        return -EMFILE;
    }
    struct lprs_request req = {LPRS_PIDFD, target, 0};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply;
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    int rc = ipc_call(job_port(), &msg, limit, &box);
    if (rc || box.delivery.message.size != sizeof reply) {
        rc = -EIO;
    } else {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
        rc = reply.result;
        if (!rc) {
            if (box.delivery.message.count != 1) {
                rc = -EPROTO;
            } else {
                rc = install_stream(PIDFD, ipc_detach(&box, 0), flags | O_CLOEXEC | O_RDWR);
                if (rc >= 0) {
                    description_for(rc)->token = target;
                }
            }
        }
    }
    ipc_release(&box);
    return rc;
}

static int interval_ns(struct timeval t, uint64_t *ns)
{
    if ((unsigned long)t.tv_usec >= 1000000) {
        return -EINVAL;
    }
    return to_ns((struct timespec){t.tv_sec, t.tv_usec * 1000}, ns);
}

static long interval_timer(registers *r)
{
    if (r->rax != SYS_alarm && r->rdi != ITIMER_REAL) {
        return -EINVAL;
    }
    struct lprs_alarm q = {.op = LPRS_ALARM, .set = r->rax != SYS_getitimer};
    struct itimerval *out = (void *)(q.set ? r->rdx : r->rsi);
    if (r->rax == SYS_alarm) {
        q.first = (unsigned)r->rdi * UINT64_C(1000000000);
        out = NULL;
    } else if (q.set && r->rsi) {
        struct itimerval *in = (void *)r->rsi;
        if (interval_ns(in->it_value, &q.first) || interval_ns(in->it_interval, &q.period)) {
            return -EINVAL;
        }
    } else if (!q.set && !out) {
        return -EFAULT;
    }
    uint64_t now = monotonic_ns();
    if (q.first > UINT64_MAX - now) {
        return -EINVAL;
    }
    if (q.first) {
        q.first += now;
    } else {
        q.period = 0;
    }
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct lprs_response old;
    int rc = call_supervisor(&msg, &old);
    if (rc) {
        return rc;
    }
    uint64_t left = old.first > now ? old.first - now : 0;
    if (out) {
        *out =
            (struct itimerval){.it_interval = cpu_time(old.period), .it_value = cpu_time(left)};
    }
    if (r->rax == SYS_alarm) {
        return left / 1000000000 + (left % 1000000000 != 0);
    }
    return 0;
}

static long usage(int who, struct rusage *out)
{
    if (!out) {
        return -EFAULT;
    }
    uint64_t user, kernel;
    if (who == RUSAGE_CHILDREN) {
        user = child_user;
        kernel = child_kernel;
    } else if (who == RUSAGE_SELF) {
        struct pacha_task_info info;
        if (pacha_sys_task_inspect(PACHA_LIBC_SELF, &info)) {
            return -EIO;
        }
        user = info.user_ns;
        kernel = info.kernel_ns;
    } else if (who == RUSAGE_THREAD) {
        /* Thread 時計は合計のみを返す。 */
        struct pacha_time time;
        if (pacha_sys_time_read((struct pacha_value){PACHA_THREAD_CLOCK}, &time)) {
            return -EIO;
        }
        user = time.ns;
        kernel = 0;
    } else {
        return -EINVAL;
    }
    *out = (struct rusage){.ru_utime = cpu_time(user), .ru_stime = cpu_time(kernel)};
    return 0;
}

static long wait_child(int op, int who, int *status, int options, struct rusage *usage,
                       unsigned *uid)
{
    struct lprs_request req = {op, who, options};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    for (;;) {
        /* 状態を読む前に古い通知を落とす。照会と待機の間の変化は端点に残る。 */
        job_clear();
        struct lprs_response reply;
        int rc = call_supervisor(&msg, &reply);
        if (rc > 0 && status) {
            *status = reply.status;
        }
        if (rc > 0 && uid) {
            *uid = reply.uid;
        }
        /* 終了を実際に回収した一度だけ加算する。WNOWAIT と停止通知は除く。 */
        if (rc > 0 && !(options & WNOWAIT) &&
            (WIFEXITED(reply.status) || WIFSIGNALED(reply.status))) {
            child_user += reply.user_ns;
            child_kernel += reply.kernel_ns;
        }
        if (rc > 0 && usage) {
            *usage = (struct rusage){.ru_utime = cpu_time(reply.user_ns),
                                     .ru_stime = cpu_time(reply.kernel_ns)};
        }
        if (rc || (options & WNOHANG)) {
            return rc;
        }
        if (job_interrupted()) {
            return -EINTR;
        }
        rc = job_wait(CHILD_CHANGED | SIGNAL_CHANGED, PACHA_FOREVER);
        if (rc) {
            return rc;
        }
    }
}

static long wait_id(int type, int id, siginfo_t *info, int options, struct rusage *usage)
{
    /* Supervisor に登録できる子の終了通知はすべて SIGCHLD。
     * __WALL でも同じ子が待機対象になる。 */
    options &= ~__WALL;
    int events = WEXITED | WSTOPPED | WCONTINUED;
    if (!(options & events) || (options & ~(events | WNOHANG | WNOWAIT))) {
        return -EINVAL;
    }
    int nonblock = 0;
    if (type == 3) { /* P_PIDFD */
        struct description *s = description_for(id);
        if (!s || s->kind != PIDFD) {
            return -EBADF;
        }
        id = s->token;
        type = P_PID;
        nonblock = (s->state->flags & O_NONBLOCK) && !(options & WNOHANG);
        if (nonblock) {
            options |= WNOHANG;
        }
    }
    if (type == P_ALL) {
        id = -1;
    } else if (type == P_PGID) {
        if (id < 0) {
            return -EINVAL;
        }
    } else if (type != P_PID || id <= 0) {
        return -EINVAL;
    }
    int status = 0;
    unsigned uid = 0;
    int child = wait_child(type == P_PGID ? LPRS_WAIT_GROUP : LPRS_WAIT, id, &status, options,
                           usage, &uid);
    if (child < 0) {
        return child;
    }
    if (!child && nonblock) {
        return -EAGAIN;
    }
    if (!info) {
        return 0;
    }
    memset(info, 0, sizeof *info);
    if (!child) {
        return 0;
    }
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

static long wait_vfork(int child)
{
    if (child < 0) {
        return child;
    }
    /* 子は別Taskで動作する。execの成立か終了まで親を再開しない。 */
    while (!job_call(LPRS_VFORK, child, 0)) {
        if (job_wait(CHILD_CHANGED, PACHA_FOREVER)) {
            return -EIO;
        }
    }
    return child;
}

long clone_process(registers *r, uint64_t flags, uint64_t signal, uint64_t stack, uint64_t size,
                   uint64_t parent, uint64_t child, uint64_t tls, uint64_t pidfd)
{
    const unsigned supported = CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID |
                               CLONE_SETTLS | CLONE_PIDFD | CLONE_VM | CLONE_VFORK;
    if (requests_namespace(flags)) return -EPERM;
    if (signal != SIGCHLD || (flags & ~supported)) {
        return -ENOSYS;
    }
    if ((flags & CLONE_VM) && !(flags & CLONE_VFORK)) {
        return -ENOSYS;
    }
    if ((flags & CLONE_SETTLS) && tls >= (1ull << 47)) {
        return -EINVAL;
    }
    if ((flags & CLONE_PIDFD) && (flags & CLONE_PARENT_SETTID) && parent == pidfd) {
        return -EINVAL;
    }
    if (stack >= (1ull << 47) || size >= (1ull << 47) - stack || (!stack && size)) {
        return -EINVAL;
    }
    if (((flags & CLONE_PARENT_SETTID) && !parent) ||
        ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) && !child) ||
        ((flags & CLONE_PIDFD) && !pidfd)) {
        return -EFAULT;
    }

    registers context = *r;
    if (stack) {
        context.rsp = stack + size;
    }
    if (flags & CLONE_SETTLS) {
        context.fs = tls;
    }

    int *set = flags & CLONE_CHILD_SETTID ? (void *)child : NULL;
    int *clear = flags & CLONE_CHILD_CLEARTID ? (void *)child : NULL;
    int *event = flags & CLONE_PIDFD ? (void *)pidfd : NULL;
    int id = fork_with_tid(&context, set, clear, event);
    if (id < 0) {
        return id;
    }

    if (flags & CLONE_PARENT_SETTID) {
        *(int *)parent = id;
    }
    return flags & CLONE_VFORK ? wait_vfork(id) : id;
}

long process_call(registers *r)
{
    long a = r->rdi, b = r->rsi, c = r->rdx;

    switch (r->rax) {
    case SYS_exit_group:
        _Exit(a);
    case SYS_getitimer:
    case SYS_setitimer:
    case SYS_alarm:
        return interval_timer(r);
    case SYS_pidfd_open:
        return open_pidfd(a, b);
    case SYS_pidfd_send_signal: {
        struct description *s = description_for(a);
        if (!s || s->kind != PIDFD) {
            return -EBADF;
        }
        if (c || r->r10) {
            return -EINVAL;
        }
        return job_call(LPRS_KILL, s->token, b);
    }
    case SYS_times: {
        /* x86_64 の USER_HZ は /proc/stat と同じ 100。 */
        const uint64_t tick_ns = 10000000;
        if (a) {
            if (!guest_accessible((void *)a, sizeof(struct tms), PACHA_VM_WRITE)) return -EFAULT;
            struct pacha_task_info info;
            if (pacha_sys_task_inspect(PACHA_LIBC_SELF, &info)) return -EIO;
            *(struct tms *)a = (struct tms){
                .tms_utime = info.user_ns / tick_ns,
                .tms_stime = info.kernel_ns / tick_ns,
                .tms_cutime = child_user / tick_ns,
                .tms_cstime = child_kernel / tick_ns,
            };
        }
        return monotonic_ns() / tick_ns;
    }
    case SYS_getrusage:
        return usage(a, (void *)b);
    case SYS_getpid:
        return pid;
    case SYS_clone3:
    case SYS_set_robust_list:
    case SYS_get_robust_list:
    case SYS_exit:
    case SYS_gettid:
    case SYS_set_tid_address:
        return thread_call(r);
    case SYS_getppid:
        return job_call(LPRS_PARENT, 0, 0);
    case SYS_getpgrp:
        return job_call(LPRS_GETPGID, 0, 0);
    case SYS_getpgid:
        return job_call(LPRS_GETPGID, a, 0);
    case SYS_setpgid:
        return job_call(LPRS_SETPGID, a, b);
    case SYS_getsid:
        return job_call(LPRS_GETSID, a, 0);
    case SYS_setsid:
        return job_call(LPRS_SETSID, 0, 0);
    case SYS_seccomp:
        return seccomp_call(a, b, (void *)c);
    case SYS_prctl:
        if (a == PR_SET_NAME || a == PR_GET_NAME)
            return thread_name((char *)b, a == PR_SET_NAME);
        if (a == PR_SET_SECCOMP) return seccomp_prctl(b, (void *)c);
        if (a == PR_GET_SECCOMP) return seccomp_mode();
        if (a == PR_SET_PDEATHSIG)
            return (unsigned long)b > 64 ? -EINVAL : job_call(LPRS_SET_PDEATHSIG, b, 0);
        if (a == PR_GET_PDEATHSIG) {
            if (!guest_accessible((void *)b, sizeof(int), PACHA_VM_WRITE)) return -EFAULT;
            int sig = job_call(LPRS_GET_PDEATHSIG, 0, 0);
            if (sig < 0) return sig;
            *(int *)b = sig;
            return 0;
        }
        if (a == PR_SET_CHILD_SUBREAPER) {
            return job_call(LPRS_SUBREAPER, b, 0);
        }
        if (a != PR_GET_CHILD_SUBREAPER) {
            return credential_call(r);
        }
        if (!b) {
            return -EFAULT;
        }
        *(int *)b = job_call(LPRS_GET_SUBREAPER, 0, 0);
        return 0;
    case SYS_fork:
        return fork_task(r);
    case SYS_vfork:
        return wait_vfork(fork_task(r));
    case SYS_clone:
        if (a & CLONE_THREAD) {
            return thread_call(r);
        }
        return clone_process(r, a & ~255ul, a & 255, b, 0, c, r->r10, r->r8, c);
    case SYS_execve:
        return load_program(r, (void *)a, (void *)b, (void *)c);
    case SYS_execveat:
        return load_at(r, a, (void *)b, (void *)c, (void *)r->r10, r->r8, 0);
    case SYS_wait4:
        c = (int)c & ~__WALL;
        if (c & ~(WNOHANG | WUNTRACED | WCONTINUED)) {
            return -EINVAL;
        }
        a = (int)a;
        if (a == INT32_MIN) {
            return -ESRCH;
        }
        if (a == 0 || a < -1) {
            return wait_child(LPRS_WAIT_GROUP, -a, (void *)b, c | WEXITED, (void *)r->r10,
                              NULL);
        }
        return wait_child(LPRS_WAIT, a, (void *)b, c | WEXITED, (void *)r->r10, NULL);
    case SYS_waitid:
        return wait_id(a, b, (void *)c, r->r10, (void *)r->r8);
    case SYS_tgkill:
        if (b != a) {
            return -ESRCH;
        }
        return job_call(LPRS_KILL, a, c);
    case SYS_kill:
    case SYS_tkill:
        return job_call(LPRS_KILL, a, b);
    default:
        return signal_call(r);
    }
}
int process_id(void)
{
    return pid;
}

void restore_pid(int value)
{
    pid = value;
}
