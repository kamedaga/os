/* Run without arguments on Linux, with "run" on the current PachaOS LPR.
 * Each check runs in a child because filters cannot be removed.
 * A passing compatibility test does not imply isolation from native calls. */
#define _GNU_SOURCE
#include <cpuid.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define PACHA_PR_EXEC_LPR 0x50414348
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000u
#endif
#ifndef SECCOMP_RET_LOG
#define SECCOMP_RET_LOG 0x7ffc0000u
#endif
#ifndef SECCOMP_RET_USER_NOTIF
#define SECCOMP_RET_USER_NOTIF 0x7fc00000u
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC_ESRCH
#define SECCOMP_FILTER_FLAG_TSYNC_ESRCH (1u << 4)
#endif

static const char *self_path;
static int on_pachaos;
static int passed, failed;

static long sc_seccomp(unsigned op, unsigned flags, void *args)
{
    return syscall(SYS_seccomp, op, flags, args);
}

/* Filter: syscall NR gets ACTION, everything else is allowed. */
static long install(long nr, uint32_t action, unsigned flags)
{
    struct sock_filter insns[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, action),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = { .len = sizeof(insns) / sizeof(insns[0]), .filter = insns };
    return sc_seccomp(SECCOMP_SET_MODE_FILTER, flags, &prog);
}

/* The Seccomp and Seccomp_filters values of /proc/self/status, -1 if absent. */
static void proc_status(long *mode, long *filters, long *nnp)
{
    *mode = *filters = *nnp = -1;
    char buf[4096];
    int fd = open("/proc/self/status", O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    for (char *line = strtok(buf, "\n"); line; line = strtok(0, "\n")) {
        if (!strncmp(line, "Seccomp:", 8)) *mode = strtol(line + 8, 0, 10);
        else if (!strncmp(line, "Seccomp_filters:", 16)) *filters = strtol(line + 16, 0, 10);
        else if (!strncmp(line, "NoNewPrivs:", 11)) *nnp = strtol(line + 11, 0, 10);
    }
}

#define CHECK(cond, ...) do { if (!(cond)) { printf("  " __VA_ARGS__); printf(" [%s:%d]\n", __FILE__, __LINE__); return 1; } } while (0)

static long errno_of(long ret) { return ret == -1 ? errno : 0; }

/* ---- the checks; each returns 0 on success and runs in a child ---- */

static int t_action_avail(void)
{
    static const struct { uint32_t action; int err; } cases[] = {
        { SECCOMP_RET_KILL_PROCESS, 0 }, { SECCOMP_RET_KILL_THREAD, 0 },
        { SECCOMP_RET_TRAP, 0 }, { SECCOMP_RET_ERRNO, 0 },
        { SECCOMP_RET_USER_NOTIF, -1 }, { SECCOMP_RET_TRACE, 0 },
        { SECCOMP_RET_LOG, 0 }, { SECCOMP_RET_ALLOW, 0 },
        { 0x12340000u, EOPNOTSUPP },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t action = cases[i].action;
        /* PachaOS has no notification listener, Linux does. */
        const int want = cases[i].err >= 0 ? cases[i].err : on_pachaos ? EOPNOTSUPP : 0;
        long r = sc_seccomp(SECCOMP_GET_ACTION_AVAIL, 0, &action);
        CHECK(errno_of(r) == want, "action %#x: r=%ld errno=%d", action, r, errno);
    }
    uint32_t action = SECCOMP_RET_ALLOW;
    CHECK(sc_seccomp(SECCOMP_GET_ACTION_AVAIL, 1, &action) == -1 && errno == EINVAL, "flags");
    CHECK(sc_seccomp(SECCOMP_GET_ACTION_AVAIL, 0, (void *)8) == -1 && errno == EFAULT, "fault");
    /* No USER_NOTIF on PachaOS, so it offers no notification sizes. */
    uint16_t sizes[3];
    long r = sc_seccomp(SECCOMP_GET_NOTIF_SIZES, 0, sizes);
    CHECK(on_pachaos ? r == -1 && errno == EINVAL : r == 0, "notif sizes r=%ld", r);
    CHECK(sc_seccomp(99, 0, 0) == -1 && errno == EINVAL, "unknown op");
    return 0;
}

static int t_install_errors(void)
{
    struct sock_filter ok[] = { BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
    struct sock_fprog prog = { .len = 1, .filter = ok };
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 1u << 20, &prog) == -1 && errno == EINVAL, "flags");
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, (void *)8) == -1 && errno == EFAULT, "fprog fault");
    prog.len = 0;
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == -1 && errno == EINVAL, "len 0");
    prog.len = 4097;
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == -1 && errno == EINVAL, "len 4097");
    prog.len = 1;
    prog.filter = 0;
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == -1 && errno == EINVAL, "null filter");
    prog.filter = (void *)8;
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == -1 && errno == EFAULT, "filter fault");
    struct sock_filter bad[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 64), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW) };
    prog.len = 2;
    prog.filter = bad;
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == -1 && errno == EINVAL, "verifier");
    struct sock_filter noret[] = { BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0) };
    prog.len = 1;
    prog.filter = noret;
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == -1 && errno == EINVAL, "no ret");
    CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 0, "still disabled");
    return 0;
}

/* ローダーによる書換えの後で作った syscall も同じフィルターを通す。 */
static int check_pku(void)
{
    unsigned a, b, c, d;
    if (!on_pachaos || !__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(c & (1u << 4)))
        return 0;
    __asm__ volatile("rdpkru" : "=a"(a), "=d"(d) : "c"(0));
    CHECK(a == 1, "guest pkru=%x", a);
    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED, "code page");
    const unsigned char code[] = {0xb8, SYS_getppid, 0, 0, 0, 0x0f, 0x05, 0xc3};
    memcpy(page, code, sizeof code);
    CHECK(!mprotect(page, 4096, PROT_READ | PROT_EXEC), "publish code");
    CHECK(((long (*)(void))page)() == -77, "direct syscall filter");
    CHECK(!mprotect(page, 4096, PROT_READ | PROT_WRITE), "reopen page");
    page[0] = 0x0f;
    page[1] = 0x01;
    page[2] = 0xef;
    CHECK(mprotect(page, 4096, PROT_READ | PROT_EXEC) == -1 && errno == EACCES,
          "unsafe code refused");
    page[0] = 0xc3;
    CHECK(!munmap(page, 4096), "unmap code");
    return 0;
}

static int t_errno(void)
{
    long mode, filters, nnp;
    proc_status(&mode, &filters, &nnp);
    CHECK(mode == 0 && filters == 0, "status before %ld %ld", mode, filters);
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0, "nnp");
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 77, 0) == 0, "install errno=%d", errno);
    CHECK(syscall(SYS_getppid) == -1 && errno == 77, "getppid errno=%d", errno);
    CHECK(!check_pku(), "PKU");
    CHECK(syscall(SYS_getpid) > 0, "getpid");
    CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2, "prctl get");
    proc_status(&mode, &filters, &nnp);
    CHECK(mode == 2 && filters == 1 && nnp == 1, "status %ld %ld %ld", mode, filters, nnp);
    /* ERRNO data is capped at MAX_ERRNO. */
    CHECK(install(SYS_getuid, SECCOMP_RET_ERRNO | 0xffff, 0) == 0, "install 2");
    CHECK(syscall(SYS_getuid) == -1 && errno == 4095, "cap errno=%d", errno);
    proc_status(&mode, &filters, &nnp);
    CHECK(filters == 2, "filters %ld", filters);
    /* Strict cannot replace filter mode. */
    CHECK(prctl(PR_SET_SECCOMP, SECCOMP_MODE_STRICT, 0, 0, 0) == -1 && errno == EINVAL, "strict");
    return 0;
}

static int t_prctl_filter(void)
{
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | 43),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {.len = 4, .filter = code};
    CHECK(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0) == 0, "prctl filter");
    code[2].k = SECCOMP_RET_ALLOW;
    CHECK(syscall(SYS_getppid) == -1 && errno == 43, "filter was not copied");
    return 0;
}

static int t_fast_ids(void)
{
    const int ids[] = {SYS_getpid, SYS_gettid, SYS_getuid, SYS_geteuid, SYS_getgid, SYS_getegid};
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
        CHECK(install(ids[i], SECCOMP_RET_ERRNO | 42, 0) == 0, "install %d", ids[i]);
        CHECK(syscall(ids[i]) == -1 && errno == 42, "fast id %d", ids[i]);
    }
    return 0;
}

static int t_chain_precedence(void)
{
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 5, 0) == 0, "1");
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 6, 0) == 0, "2");
    CHECK(syscall(SYS_getppid) == -1 && errno == 6, "newest wins a tie: %d", errno);
    CHECK(install(SYS_getppid, SECCOMP_RET_LOG, 0) == 0, "3");
    CHECK(syscall(SYS_getppid) == -1 && errno == 6, "errno beats log: %d", errno);
    CHECK(install(SYS_getppid, SECCOMP_RET_ALLOW, 0) == 0, "4");
    CHECK(syscall(SYS_getppid) == -1 && errno == 6, "errno beats allow: %d", errno);
    return 0;
}

static int t_log_trace(void)
{
    CHECK(install(SYS_getppid, SECCOMP_RET_LOG, SECCOMP_FILTER_FLAG_LOG) == 0, "log");
    CHECK(syscall(SYS_getppid) == getppid() && getppid() > 0, "log allows");
    /* No tracer: TRACE fails the syscall with ENOSYS. */
    CHECK(install(SYS_getuid, SECCOMP_RET_TRACE | 3, 0) == 0, "trace");
    CHECK(syscall(SYS_getuid) == -1 && errno == ENOSYS, "trace errno=%d", errno);
    return 0;
}

static volatile sig_atomic_t trap_count;
static siginfo_t trap_info;
void *trap_expected_ip; /* named by the asm below */

static void sigsys_handler(int sig, siginfo_t *info, void *raw)
{
    (void)sig;
    ucontext_t *uc = raw;
    trap_info = *info;
    trap_count++;
    /* The syscall's result is the context's RAX (Linux leaves the number
     * there); the handler supplies one. */
    uc->uc_mcontext.gregs[REG_RAX] = (greg_t)(trap_count == 1 ? 4242 : 4343);
}

static long trap_syscall(long nr)
{
    long ret;
    __asm__ volatile(
        "lea 1f(%%rip), %%rdx\n\t"
        "mov %%rdx, trap_expected_ip(%%rip)\n\t"
        "syscall\n"
        "1:"
        : "=a"(ret) : "a"(nr) : "rcx", "r11", "rdx", "memory");
    return ret;
}

static int t_trap(void)
{
    struct sigaction sa = { .sa_sigaction = sigsys_handler, .sa_flags = SA_SIGINFO };
    sigemptyset(&sa.sa_mask);
    CHECK(sigaction(SIGSYS, &sa, 0) == 0, "sigaction");
    CHECK(install(SYS_getppid, SECCOMP_RET_TRAP | 0x1234, 0) == 0, "install");
    long r = trap_syscall(SYS_getppid);
    CHECK(trap_count == 1, "count %d", (int)trap_count);
    CHECK(r == 4242, "result %ld", r);
    CHECK(trap_info.si_signo == SIGSYS && trap_info.si_code == 1 /* SYS_SECCOMP */,
        "signo %d code %d", trap_info.si_signo, trap_info.si_code);
    CHECK(trap_info.si_errno == 0x1234, "si_errno %#x", trap_info.si_errno);
    CHECK(trap_info.si_syscall == SYS_getppid, "si_syscall %d", trap_info.si_syscall);
    CHECK(trap_info.si_arch == AUDIT_ARCH_X86_64, "si_arch %#x", trap_info.si_arch);
    CHECK(trap_info.si_call_addr == trap_expected_ip, "call_addr %p want %p",
        trap_info.si_call_addr, trap_expected_ip);
    /* Through libc too, and the process keeps running normally. */
    r = syscall(SYS_getppid);
    CHECK(trap_count == 2 && r == 4343, "second %d %ld", (int)trap_count, r);
    CHECK(syscall(SYS_getpid) > 0, "getpid");
    return 0;
}

static int t_trap_blocked(void)
{
    /* A blocked SIGSYS is forced: default action, process dies (parent
     * expects SIGSYS). */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGSYS);
    sigprocmask(SIG_BLOCK, &set, 0);
    if (install(SYS_getppid, SECCOMP_RET_TRAP, 0) != 0) return 1;
    syscall(SYS_getppid);
    return 1;
}

static int t_kill_process(void)
{
    if (install(SYS_getppid, SECCOMP_RET_KILL_PROCESS, 0) != 0) return 1;
    syscall(SYS_getppid);
    return 1;
}

static int t_kill_thread_last(void)
{
    if (install(SYS_getppid, SECCOMP_RET_KILL_THREAD, 0) != 0) return 1;
    syscall(SYS_getppid);
    return 1;
}

static void *kill_thread_body(void *arg)
{
    (void)arg;
    syscall(SYS_getppid);
    return (void *)1;
}

static int t_kill_thread_other(void)
{
    /* Only the calling thread dies; the process continues. The killed
     * thread is never joinable as having returned, so detach it and check
     * the process survives. */
    CHECK(install(SYS_getppid, SECCOMP_RET_KILL_THREAD, 0) == 0, "install");
    pthread_t t;
    CHECK(pthread_create(&t, 0, kill_thread_body, 0) == 0, "create");
    usleep(300 * 1000);
    CHECK(syscall(SYS_getpid) > 0, "alive");
    return 0;
}

static int t_strict(void)
{
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_STRICT, 0, 0, 0) != 0) return 1;
    static const char msg[] = "  strict write ok\n";
    if (syscall(SYS_write, 1, msg, sizeof(msg) - 1) != (long)sizeof(msg) - 1) syscall(SYS_exit, 2);
    syscall(SYS_getpid);
    syscall(SYS_exit, 3);
    return 1;
}

static int t_strict_exit(void)
{
    if (sc_seccomp(SECCOMP_SET_MODE_STRICT, 0, 0) != 0) return 1;
    syscall(SYS_exit, 0);
    return 1;
}

static int t_fork(void)
{
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 33, 0) == 0, "install");
    pid_t pid = fork();
    if (pid == 0) {
        if (syscall(SYS_getppid) != -1 || errno != 33) _exit(10);
        long mode, filters, nnp;
        proc_status(&mode, &filters, &nnp);
        if (mode != 2 || filters != 1) _exit(11);
        /* A child's own filter stays its own. */
        if (install(SYS_getuid, SECCOMP_RET_ERRNO | 34, 0) != 0) _exit(12);
        if (syscall(SYS_getuid) != -1 || errno != 34) _exit(13);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid, "wait");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child status %#x", status);
    CHECK(syscall(SYS_getuid) >= 0, "parent unaffected by the child's filter");
    return 0;
}

static int exec_check(void)
{
    /* Running in the new image: the filters came across execve. */
    long mode, filters, nnp;
    proc_status(&mode, &filters, &nnp);
    CHECK(mode == 2 && filters == 2, "status %ld %ld", mode, filters);
    CHECK(syscall(SYS_getppid) == -1 && errno == 44, "getppid errno=%d", errno);
    CHECK(syscall(SYS_getuid) == -1 && errno == 45, "getuid errno=%d", errno);
    CHECK(prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2, "prctl get");
    return 0;
}

static int t_exec(void)
{
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 44, 0) == 0, "install 1");
    CHECK(install(SYS_getuid, SECCOMP_RET_ERRNO | 45, SECCOMP_FILTER_FLAG_LOG) == 0, "install 2");
    char *argv[] = { (char *)self_path, "exec-check", 0 };
    execv(self_path, argv);
    CHECK(0, "execv errno=%d", errno);
}

static int t_exec_strict_kept(void)
{
    /* Strict mode survives execve only as far as execve itself is allowed,
     * which it is not: the exec kills the process. */
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_STRICT, 0, 0, 0) != 0) return 1;
    char *argv[] = { (char *)self_path, "exec-check", 0 };
    syscall(SYS_execve, self_path, argv, 0);
    return 1;
}

static int t_exec_unisolated(void)
{
    /* PachaOS: a runtime without seccomp cannot take a filtered process. */
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 1, 0) == 0, "install");
    char *argv[] = { (char *)self_path, "exec-check", 0 };
    long r = prctl(PACHA_PR_EXEC_LPR, (unsigned long)self_path, (unsigned long)argv,
        (unsigned long)environ, (unsigned long)"default");
    CHECK(r == -1 && errno == EPERM, "r=%ld errno=%d", r, errno);
    CHECK(syscall(SYS_getppid) == -1 && errno == 1, "filter kept");
    return 0;
}

static volatile int tsync_go, tsync_seen;

static void *tsync_body(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&tsync_go, __ATOMIC_ACQUIRE)) usleep(1000);
    long r = syscall(SYS_getppid);
    tsync_seen = r == -1 ? errno : -1;
    return 0;
}

static int t_tsync(void)
{
    pthread_t t;
    CHECK(pthread_create(&t, 0, tsync_body, 0) == 0, "create");
    long r = install(SYS_getppid, SECCOMP_RET_ERRNO | 55, SECCOMP_FILTER_FLAG_TSYNC);
    CHECK(r == 0, "tsync r=%ld errno=%d", r, errno);
    __atomic_store_n(&tsync_go, 1, __ATOMIC_RELEASE);
    pthread_join(t, 0);
    CHECK(tsync_seen == 55, "thread saw %d", tsync_seen);
    return 0;
}

static volatile int diverge_ready, diverge_done;
static pid_t diverge_tid;

static void *diverge_body(void *arg)
{
    (void)arg;
    diverge_tid = (pid_t)syscall(SYS_gettid);
    /* A filter only this thread has: the chains no longer descend from one
     * another, so a TSYNC from the main thread must fail with this TID. */
    install(SYS_getuid, SECCOMP_RET_ERRNO | 9, 0);
    __atomic_store_n(&diverge_ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&diverge_done, __ATOMIC_ACQUIRE)) usleep(1000);
    return 0;
}

static int t_tsync_conflict(void)
{
    pthread_t t;
    CHECK(pthread_create(&t, 0, diverge_body, 0) == 0, "create");
    while (!__atomic_load_n(&diverge_ready, __ATOMIC_ACQUIRE)) usleep(1000);
    CHECK(syscall(SYS_getuid) >= 0, "main thread has no filter");
    CHECK(install(SYS_getpid, SECCOMP_RET_ERRNO | 8, 0) == 0, "main filter");
    long r = install(SYS_getppid, SECCOMP_RET_ERRNO | 7, SECCOMP_FILTER_FLAG_TSYNC);
    CHECK(r == diverge_tid, "tsync r=%ld tid=%d", r, diverge_tid);
    r = install(SYS_getppid, SECCOMP_RET_ERRNO | 7,
        SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_TSYNC_ESRCH);
    CHECK(r == -1 && errno == ESRCH, "esrch r=%ld errno=%d", r, errno);
    CHECK(syscall(SYS_getppid) > 0, "failed tsync installed nothing");
    __atomic_store_n(&diverge_done, 1, __ATOMIC_RELEASE);
    pthread_join(t, 0);
    return 0;
}

static int t_thread_inherit(void)
{
    CHECK(install(SYS_getppid, SECCOMP_RET_ERRNO | 66, 0) == 0, "install");
    tsync_go = 1;
    pthread_t t;
    CHECK(pthread_create(&t, 0, tsync_body, 0) == 0, "create");
    pthread_join(t, 0);
    CHECK(tsync_seen == 66, "new thread saw %d", tsync_seen);
    return 0;
}

static int t_args(void)
{
    /* A filter on an argument: kill(getpid(), 0) is refused, signal 0 to
     * anything else still works. */
    struct sock_filter insns[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_kill, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | 99),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = { .len = 6, .filter = insns };
    CHECK(sc_seccomp(SECCOMP_SET_MODE_FILTER, 0, &prog) == 0, "install");
    CHECK(kill(getpid(), 0) == -1 && errno == 99, "sig 0 errno=%d", errno);
    signal(SIGUSR1, SIG_IGN);
    CHECK(kill(getpid(), SIGUSR1) == 0, "sig usr1");
    return 0;
}

struct check {
    const char *name;
    int (*fn)(void);
    int signal;      /* expected terminating signal, or 0 for exit 0 */
    int pachaos_only;
};

static const struct check checks[] = {
    { "action-avail", t_action_avail, 0, 0 },
    { "install-errors", t_install_errors, 0, 0 },
    { "errno", t_errno, 0, 0 },
    { "prctl-filter", t_prctl_filter, 0, 0 },
    { "fast-ids", t_fast_ids, 0, 0 },
    { "chain-precedence", t_chain_precedence, 0, 0 },
    { "log-trace", t_log_trace, 0, 0 },
    { "trap", t_trap, 0, 0 },
    { "trap-blocked", t_trap_blocked, SIGSYS, 0 },
    { "kill-process", t_kill_process, SIGSYS, 0 },
    { "kill-thread-last", t_kill_thread_last, SIGSYS, 0 },
    { "kill-thread-other", t_kill_thread_other, 0, 0 },
    { "strict", t_strict, SIGKILL, 0 },
    { "strict-exit", t_strict_exit, 0, 0 },
    { "args", t_args, 0, 0 },
    { "fork", t_fork, 0, 0 },
    { "thread-inherit", t_thread_inherit, 0, 0 },
    { "tsync", t_tsync, 0, 0 },
    { "tsync-conflict", t_tsync_conflict, 0, 0 },
    { "exec", t_exec, 0, 0 },
    { "exec-strict", t_exec_strict_kept, SIGKILL, 0 },
    { "exec-unisolated", t_exec_unisolated, 0, 1 },
};

int main(int argc, char **argv)
{
    self_path = argv[0][0] == '/' ? argv[0] : realpath(argv[0], 0);
    setvbuf(stdout, 0, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "exec-check")) return exec_check();
    on_pachaos = argc > 1 && !strcmp(argv[1], "run");
    if (on_pachaos && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0 && getuid() != 0) {
        CHECK(install(SYS_getppid, SECCOMP_RET_ALLOW, 0) == -1 && errno == EACCES,
              "unprivileged installation without no_new_privs");
    }
    const char *only = argc > 2 ? argv[2] : 0;
    for (unsigned i = 0; i < sizeof(checks) / sizeof(checks[0]); ++i) {
        const struct check *c = &checks[i];
        if (only && strcmp(only, c->name)) continue;
        if (c->pachaos_only && !on_pachaos) {
            printf("skip %s (PachaOS only)\n", c->name);
            continue;
        }
        pid_t pid = fork();
        if (pid == 0) {
            /* Unprivileged filter installation requires no_new_privs. */
            if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) _exit(1);
            _exit(c->fn() ? 1 : 0);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid) {
            printf("FAIL %s: waitpid errno %d\n", c->name, errno);
            failed++;
            continue;
        }
        int ok = c->signal ? WIFSIGNALED(status) && WTERMSIG(status) == c->signal :
            WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (ok) {
            passed++;
            printf("ok %s\n", c->name);
        } else {
            failed++;
            if (WIFSIGNALED(status))
                printf("FAIL %s: killed by %d\n", c->name, WTERMSIG(status));
            else
                printf("FAIL %s: exit %d\n", c->name, WEXITSTATUS(status));
        }
    }
    printf("summary pass=%d fail=%d\n", passed, failed);
    return failed != 0;
}
