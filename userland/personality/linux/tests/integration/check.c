#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static _Thread_local volatile int local = 73;
static volatile sig_atomic_t caught;

static void handler(int sig) { caught = sig; }
#define CHECK(expr) do { if (!(expr)) { printf("Linux check failed at %d errno=%d\n", __LINE__, errno); return 1; } } while (0)

extern int library_pid(void);

int main(int argc, char **argv)
{
    int first = argc == 2 && !strcmp(argv[1], "--first");
    CHECK(getpid() > 1 && getppid() == 1);
    if (first) CHECK(getpid() == 2);
    CHECK(library_pid() == getpid());
    /* 実行中の命令を直接読み、同じ長さの call *%rax への変換を確認する。 */
    long pid;
    unsigned opcode;
    __asm__ volatile("1: syscall; movzwl 1b(%%rip),%1"
                     : "=a"(pid), "=r"(opcode) : "0"((long)SYS_getpid)
                     : "rcx", "r11", "memory", "cc");
    CHECK(opcode == 0xd0ff && pid == getpid());
    CHECK(mprotect(NULL, 4096, PROT_WRITE | PROT_READ) < 0 && errno == EACCES);
    CHECK(signal(SIGUSR1, handler) != SIG_ERR);
    CHECK(!raise(SIGUSR1) && caught == SIGUSR1);
    int word = 1;
    CHECK(syscall(SYS_futex, &word, 128, 0, NULL) == -1 && errno == EAGAIN);
    CHECK(syscall(SYS_futex, &word, 129, 1) == 0);
    int fd = open("/data", O_RDONLY);
    CHECK(fd == 3);
    int duplicate = dup(fd);
    CHECK(duplicate == 4 && fcntl(duplicate, F_SETFD, FD_CLOEXEC) == 0);
    char *args[] = {"/data", NULL};
    CHECK(execve(args[0], args, NULL) == -1 && errno == EACCES);
    CHECK(fcntl(duplicate, F_GETFD) == FD_CLOEXEC && !close(duplicate));
    CHECK(close(7) == -1 && errno == EBADF);
    char *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED && *p == 'P');
    CHECK(!munmap(p, 4096));
    int *gate = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(gate != MAP_FAILED);
    caught = 0;
    pid_t child = fork();
    CHECK(child >= 0);
    if (first) CHECK(child == 0 || child == 3);
    if (!child) {
        __atomic_store_n(gate, 1, __ATOMIC_RELEASE);
        syscall(SYS_futex, gate, 1, 1);
        while (!caught) __asm__ volatile("pause");
        CHECK(caught == SIGUSR1);
        char first;
        CHECK(read(fd, &first, 1) == 1 && first == 'P' && !close(fd));
        local = 42;
        _exit(local);
    }
    while (!__atomic_load_n(gate, __ATOMIC_ACQUIRE))
        CHECK(syscall(SYS_futex, gate, 0, 0, NULL) == 0 || errno == EAGAIN);
    CHECK(!kill(child, SIGUSR1));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WEXITSTATUS(status) == 42 && local == 73);
    CHECK(!caught && !munmap(gate, 4096));
    char next;
    CHECK(read(fd, &next, 1) == 1 && next == 'a' && !close(fd));
    puts("Linux fork TLS signal futex mmap passed");
    return 0;
}
