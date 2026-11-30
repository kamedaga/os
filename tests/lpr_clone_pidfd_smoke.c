// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int child(void *unused)
{
    (void)unused;
    return 12;
}

static int check_inherited_pidfd(int fd)
{
    struct pollfd event = { .fd = fd, .events = POLLIN };
    return poll(&event, 1, 3000) == 1 && (event.revents & POLLIN);
}

static void exec_with_pidfd(const char *path, int fd)
{
    const int duplicate = fcntl(fd, F_DUPFD, 0);
    if (duplicate < 0) _exit(4);
    char original_arg[16], duplicate_arg[16];
    snprintf(original_arg, sizeof(original_arg), "%d", fd);
    snprintf(duplicate_arg, sizeof(duplicate_arg), "%d", duplicate);
    execl(path, path, "--check-exec", original_arg, duplicate_arg, (char *)NULL);
    _exit(5);
}

static int check_double_fork(const char *path, int fd)
{
    pid_t intermediate = fork();
    if (intermediate < 0) return 0;
    if (intermediate == 0) {
        if (!check_inherited_pidfd(fd)) _exit(1);
        pid_t grandchild = fork();
        if (grandchild < 0) _exit(2);
        if (grandchild == 0) {
            if (!check_inherited_pidfd(fd)) _exit(3);
            exec_with_pidfd(path, fd);
        }
        int status;
        _exit(waitpid(grandchild, &status, 0) != grandchild || status != 0);
    }
    int status;
    return waitpid(intermediate, &status, 0) == intermediate && status == 0;
}

static int run(const char *path)
{
    errno = 0;
    if (syscall(SYS_waitid, 3, INT_MAX, NULL, WEXITED | WNOHANG, NULL) != -1 || errno != EBADF)
        return 1;
    static _Alignas(16) char stack[65536];
    const int flags = CLONE_PIDFD | CLONE_VFORK | CLONE_VM | SIGCHLD;
    int fd = -1;
    if (clone(child, stack + sizeof(stack), flags, NULL, NULL) != -1 || errno != EFAULT)
        return 2;
    if (clone(child, stack + sizeof(stack), flags | CLONE_PARENT_SETTID, NULL, &fd) != -1 ||
            errno != EINVAL)
        return 3;
    pid_t pid = clone(child, stack + sizeof(stack), flags, NULL, &fd);
    if (pid < 0 || fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC ||
        (fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDWR) return 4;
    struct pollfd event = { .fd = fd, .events = POLLIN };
    if (poll(&event, 1, 3000) != 1 || !(event.revents & POLLIN)) return 5;
    if (!check_double_fork(path, fd)) return 8;
    siginfo_t info = {0};
    if (waitid(3, fd, &info, WEXITED) < 0 || info.si_pid != pid ||
            info.si_code != CLD_EXITED || info.si_status != 12) return 6;
    return close(fd) != 0 ? 7 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--check-exec") == 0) {
        const int original = atoi(argv[2]);
        const int duplicate = atoi(argv[3]);
        return fcntl(original, F_GETFD) != -1 || errno != EBADF ||
            fcntl(duplicate, F_GETFD) != 0 || !check_inherited_pidfd(duplicate);
    }
    const int status = run(argv[0]);
    printf("CLONE_PIDFD %s status=%d errno=%d\n", status ? "FAIL" : "PASS", status, errno);
    if (getpid() == 1) {
        FILE *out = fopen("/clone-pidfd-result", "w");
        if (out) {
            fprintf(out, "CLONE_PIDFD %s status=%d errno=%d\n",
                status ? "FAIL" : "PASS", status, errno);
            fflush(out);
            fsync(fileno(out));
            fclose(out);
            sync();
        }
        for (;;) pause();
    }
    return status;
}
