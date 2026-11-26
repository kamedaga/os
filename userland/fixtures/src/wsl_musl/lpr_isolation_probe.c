/* Real-hardware probe for the isolated LPR (ISOLATION.md). Each line is
 * "name PASS|FAIL detail"; the last line is "lpr_isolation_probe PASS" only
 * when every check passed. Run with `pacha-run --lpr isolated`. */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#define WINDOW_BASE 0x00007e0000000000ull

static int failures;
static void report(const char *name, int ok, long detail)
{
    printf("%s %s %ld\n", name, ok ? "PASS" : "FAIL", detail);
    if (!ok) failures++;
}

static sigjmp_buf jump;
static volatile sig_atomic_t faulted;
static void on_segv(int signo) { (void)signo; faulted = 1; siglongjmp(jump, 1); }

static void *map_code(const unsigned char *code, size_t n)
{
    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return NULL;
    memset(page, 0xcc, 4096);
    memcpy(page, code, n);
    return page;
}

int main(void)
{
    /* stdout is a pipe under ssh: keep every line if a test kills us. */
    setvbuf(stdout, NULL, _IONBF, 0);
    report("getpid", getpid() > 0, getpid());
    /* A raw SYSCALL that zpoline never saw: mov $39,%eax; syscall; ret. */
    static const unsigned char raw[] = { 0xb8, 39, 0, 0, 0, 0x0f, 0x05, 0xc3 };
    void *code = map_code(raw, sizeof(raw));
    int status = code ? mprotect(code, 4096, PROT_READ | PROT_EXEC) : -1;
    long pid = status == 0 ? ((long (*)(void))code)() : -1;
    report("raw_syscall", status == 0 && pid == getpid(), pid);
    /* A page with a WRPKRU (xor %ecx; xor %edx; wrpkru; ret) never executes. */
    static const unsigned char gate[] = { 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xef, 0xc3 };
    void *bad = map_code(gate, sizeof(gate));
    errno = 0;
    status = bad ? mprotect(bad, 4096, PROT_READ | PROT_EXEC) : 0;
    report("wrpkru_refused", status == -1 && errno == EACCES, errno);
    errno = 0;
    status = mprotect(code, 4096, PROT_READ | PROT_WRITE | PROT_EXEC);
    report("rwx_refused", status == -1 && errno == EACCES, errno);
    errno = 0;
    void *wx = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report("mmap_rwx_refused", wx == MAP_FAILED && errno == EACCES, errno);
    /* Runtime memory is outside the guest's address space. */
    errno = 0;
    long n = write(1, (const void *)(uintptr_t)(WINDOW_BASE + 4096), 16);
    report("write_runtime_ptr", n == -1 && errno == EFAULT, errno);
    struct iovec vec = { (void *)(uintptr_t)WINDOW_BASE, 16 };
    errno = 0;
    n = writev(1, &vec, 1);
    report("writev_runtime_iov", n == -1 && errno == EFAULT, errno);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0) {
        char byte = 'x';
        struct iovec ok_vec = { &byte, 1 };
        struct msghdr msg = { .msg_iov = &ok_vec, .msg_iovlen = 1,
            .msg_control = (void *)(uintptr_t)WINDOW_BASE, .msg_controllen = 64 };
        /* musl's sendmsg copies msg_control in user space first; the raw
         * syscall is what hands the runtime pointer to the runtime. */
        errno = 0;
        n = syscall(SYS_sendmsg, pair[0], &msg, 0);
        report("sendmsg_runtime_control", n == -1 && errno == EFAULT, errno);
        msg.msg_control = NULL; msg.msg_controllen = 0;
        n = sendmsg(pair[0], &msg, 0);
        char got = 0;
        struct iovec in = { &got, 1 };
        struct msghdr rmsg = { .msg_iov = &in, .msg_iovlen = 1 };
        long r = recvmsg(pair[1], &rmsg, 0);
        report("sendmsg_recvmsg", n == 1 && r == 1 && got == 'x', r);
    } else report("socketpair", 0, errno);
    errno = 0;
    status = munmap((void *)(uintptr_t)WINDOW_BASE, 4096);
    report("munmap_runtime", status == -1 && errno == EINVAL, errno);
    errno = 0;
    void *fixed = mmap((void *)(uintptr_t)WINDOW_BASE, 4096, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    report("mmap_fixed_runtime", fixed == MAP_FAILED, errno);
    errno = 0;
    n = syscall(SYS_pkey_alloc, 0, 0);
    report("pkey_alloc", n == -1 && errno == ENOSPC, errno);
    /* A direct load of runtime memory faults with the guest PKRU. */
    struct sigaction action = { .sa_handler = on_segv };
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, NULL);
    if (!sigsetjmp(jump, 1)) {
        volatile unsigned char value = *(volatile unsigned char *)(uintptr_t)WINDOW_BASE;
        (void)value;
    }
    report("load_runtime_segv", faulted, faulted);
    faulted = 0;
    if (!sigsetjmp(jump, 1)) {
        volatile unsigned char value = *(volatile unsigned char *)(uintptr_t)0;
        (void)value;
    }
    report("load_zpoline_segv", faulted, faulted);
    printf("lpr_isolation_probe %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
