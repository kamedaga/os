#define _GNU_SOURCE
#include <sched.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/xattr.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test)                                                                            \
    do {                                                                                       \
        if (!(test))                                                                           \
            fail(#test, __LINE__);                                                             \
    } while (0)

static void fail(const char *test, int line)
{
    fprintf(stderr, "privilege test failed at %d: %s errno=%d\n", line, test, errno);
    _exit(93);
}

static unsigned effective(void)
{
    unsigned header[] = {0x20080522, 0};
    unsigned words[6];

    CHECK(!syscall(SYS_capget, header, words));
    return words[0];
}

static void attributes(void)
{
    const char *path = "/scratch/attrs";
    const char *link = "/scratch/attr-link";
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(!symlink(path, link));

    const char *name = "user.check";
    char buffer[96];
    int path_fd = open(path, O_PATH);
    CHECK(path_fd >= 0);
    CHECK(fgetxattr(path_fd, name, buffer, sizeof buffer) < 0 && errno == EBADF);
    CHECK(!close(path_fd));

    CHECK(!setxattr(path, name, "", 0, XATTR_CREATE));
    CHECK(getxattr(path, name, NULL, 0) == 0);
    CHECK(!removexattr(path, name));
    CHECK(!setxattr(path, name, "abc", 3, XATTR_CREATE));
    CHECK(fsetxattr(fd, name, "", 0, XATTR_CREATE) < 0 && errno == EEXIST);
    CHECK(getxattr(link, name, NULL, 0) == 3);
    CHECK(lgetxattr(link, name, buffer, sizeof buffer) < 0 && errno == ENODATA);
    CHECK(lsetxattr(link, name, "x", 1, 0) < 0);
    CHECK(!lsetxattr(path, name, "xyz", 3, XATTR_REPLACE));
    CHECK(getxattr(path, name, buffer, 2) < 0 && errno == ERANGE);
    CHECK(listxattr(path, NULL, 0) > 0);
    CHECK(llistxattr(link, buffer, sizeof buffer) >= 0);
    CHECK(flistxattr(fd, buffer, sizeof buffer) > 0);
    CHECK(!lremovexattr(path, name));
    CHECK(!fsetxattr(fd, name, "xyz", 3, 0));
    CHECK(!removexattr(link, name));
    CHECK(!setxattr(path, name, "xyz", 3, 0));
    CHECK(!unlink(path));
    CHECK(fgetxattr(fd, name, buffer, sizeof buffer) == 3);
    CHECK(!memcmp(buffer, "xyz", 3));
    CHECK(!fremovexattr(fd, name));
    CHECK(!close(fd));
    CHECK(!unlink(link));
    CHECK(getxattr("/bin/filecap", "security.capability", buffer, sizeof buffer) > 0);
    CHECK(removexattr("/bin/filecap", "security.capability") < 0);
    puts("Linux extended attributes passed");
}

static void *worker(void *unused)
{
    (void)unused;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    CHECK(!pthread_sigmask(SIG_BLOCK, &mask, NULL));
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(getpid() == syscall(SYS_gettid));
        CHECK(geteuid() == 1000);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    char number[24];
    snprintf(number, sizeof number, "%d", getpid());
    execl("/bin/setid", "probe", "worker", number, NULL);
    fail("worker exec", __LINE__);
    return NULL;
}

static void move_fd(int fd, int dest)
{
    CHECK(fd >= 0);
    CHECK(dup2(fd, dest) == dest);
    CHECK(!close(fd));
}

static void prepare_streams(void)
{
    int pair[2];
    CHECK(!pipe(pair));
    move_fd(pair[0], 30);
    move_fd(pair[1], 31);
    CHECK(write(31, "P", 1) == 1);

    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    move_fd(pair[0], 32);
    move_fd(pair[1], 33);
    CHECK(write(33, "S", 1) == 1);

    move_fd(eventfd(7, 0), 34);
    move_fd(timerfd_create(CLOCK_MONOTONIC, 0), 35);
    struct itimerspec timer = {.it_value.tv_nsec = 1};
    CHECK(!timerfd_settime(35, 0, &timer, NULL));

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    CHECK(!sigprocmask(SIG_BLOCK, &mask, NULL));
    move_fd(signalfd(-1, &mask, SFD_NONBLOCK), 36);

    move_fd(memfd_create("inherited", 0), 37);
    CHECK(write(37, "M", 1) == 1);
    CHECK(!lseek(37, 0, SEEK_SET));

    move_fd(epoll_create1(0), 38);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 456};
    CHECK(!epoll_ctl(38, EPOLL_CTL_ADD, 30, &event));
    CHECK(dup2(30, 39) == 39);
    CHECK(!fcntl(30, F_SETFD, FD_CLOEXEC));

    CHECK(!mkfifo("/scratch/pipe", 0600));
    move_fd(open("/scratch/pipe", O_RDWR | O_NONBLOCK), 40);
    CHECK(write(40, "F", 1) == 1);
    move_fd(inotify_init1(IN_NONBLOCK), 41);
    CHECK(inotify_add_watch(41, "/scratch", IN_CREATE) > 0);
    move_fd(open("/dev/zero", O_RDONLY), 42);
    move_fd(syscall(SYS_pidfd_open, getppid(), 0), 43);
    move_fd(epoll_create1(0), 44);
    event.events = EPOLLIN | EPOLLONESHOT;
    CHECK(!epoll_ctl(44, EPOLL_CTL_ADD, 34, &event));
    CHECK(epoll_wait(44, &event, 1, 0) == 1);
    move_fd(eventfd(1, 0), 45);
    move_fd(epoll_create1(0), 46);
    event.events = EPOLLIN | EPOLLET;
    CHECK(!epoll_ctl(46, EPOLL_CTL_ADD, 45, &event));
    CHECK(epoll_wait(46, &event, 1, 0) == 1);
    CHECK(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){3, 128}));
}

static void check_streams(void)
{
    CHECK(geteuid() == 0);
    struct rlimit limit;
    CHECK(!getrlimit(RLIMIT_NOFILE, &limit) && limit.rlim_cur == 3);
    CHECK(fcntl(46, F_GETFD) == 0);
    CHECK(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){128, 128}));
    struct epoll_event event;
    CHECK(epoll_wait(38, &event, 1, 0) == 1);
    CHECK(event.data.u64 == 456);
    CHECK(fcntl(30, F_GETFD) < 0 && errno == EBADF);
    char byte;
    CHECK(read(39, &byte, 1) == 1 && byte == 'P');
    CHECK(write(31, "p", 1) == 1);
    CHECK(read(32, &byte, 1) == 1 && byte == 'S');
    CHECK(write(33, "s", 1) == 1);
    CHECK(read(37, &byte, 1) == 1 && byte == 'M');
    CHECK(read(40, &byte, 1) == 1 && byte == 'F');
    CHECK(!unlink("/scratch/pipe"));

    CHECK(!epoll_wait(44, &event, 1, 0));
    event.events = EPOLLIN | EPOLLONESHOT;
    CHECK(!epoll_ctl(44, EPOLL_CTL_MOD, 34, &event));
    CHECK(epoll_wait(44, &event, 1, 0) == 1);

    uint64_t value;
    CHECK(!epoll_wait(46, &event, 1, 0));
    CHECK(read(45, &value, sizeof value) == sizeof value);
    CHECK(write(45, &value, sizeof value) == sizeof value);
    CHECK(epoll_wait(46, &event, 1, 0) == 1);
    CHECK(read(34, &value, 8) == 8 && value == 7);
    CHECK(read(35, &value, 8) == 8 && value >= 1);
    CHECK(!kill(getpid(), SIGUSR1));
    struct signalfd_siginfo info;
    CHECK(read(36, &info, sizeof info) == sizeof info && info.ssi_signo == SIGUSR1);
    CHECK(read(42, &byte, 1) == 1 && !byte);
    CHECK(fcntl(43, F_GETFD) == 0);
    int fd = open("/scratch/notification", O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(!close(fd));
    char events[256];
    CHECK(read(41, events, sizeof events) > 0);
    CHECK(!unlink("/scratch/notification"));
    CHECK(!setuid(1000));
    CHECK(read(39, &byte, 1) == 1 && byte == 'p');
    puts("Linux inherited descriptors passed");
}

static void wait_success(int pid)
{
    int status;
    CHECK(pid > 0);
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

static void process_clone(void)
{
    struct {
        uint64_t flags, pidfd, child_tid, parent_tid, signal, stack, size, tls;
    } args = {.signal = SIGCHLD};
    int event = -1;
    args.flags = CLONE_PIDFD;
    args.pidfd = (uintptr_t)&event;
    int child = syscall(SYS_clone3, &args, sizeof args);
    if (!child) {
        CHECK(syscall(SYS_gettid) == getpid());
        _exit(0);
    }
    CHECK(event >= 0);
    CHECK(fcntl(event, F_GETFD) == FD_CLOEXEC);
    wait_success(child);
    struct pollfd exit_event = {.fd = event, .events = POLLIN};
    CHECK(poll(&exit_event, 1, 0) == 1);
    CHECK(!close(event));

    struct rlimit limit;
    CHECK(!getrlimit(RLIMIT_NOFILE, &limit));
    struct rlimit full = {.rlim_cur = 0, .rlim_max = limit.rlim_max};
    CHECK(!setrlimit(RLIMIT_NOFILE, &full));
    CHECK(syscall(SYS_clone3, &args, sizeof args) == -1 && errno == EMFILE);
    CHECK(!setrlimit(RLIMIT_NOFILE, &limit));
    CHECK(waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
}

static void *private_files(void *argument)
{
    int fd = *(int *)argument;
    CHECK(!syscall(SYS_close_range, fd, fd, 2));
    int child = fork();
    if (!child) {
        CHECK(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
        _exit(0);
    }
    wait_success(child);
    CHECK(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    return NULL;
}

static void split_files(void)
{
    int fd = open("/data", O_RDONLY);
    CHECK(fd >= 0);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, private_files, &fd));
    CHECK(!pthread_join(thread, NULL));
    CHECK(fcntl(fd, F_GETFD) == 0);
    CHECK(!close(fd));
}

static void exercise_loader(void)
{
    char *const args[] = {"probe", "loader", NULL};
    int dir = open("/bin", O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    CHECK(syscall(SYS_execveat, dir, "sh-link", args, NULL, AT_SYMLINK_NOFOLLOW) < 0);
    CHECK(errno == ELOOP);

    int script = open("/bin/script", O_RDONLY | O_CLOEXEC);
    CHECK(script >= 0);
    CHECK(syscall(SYS_execveat, script, "", args, NULL, AT_EMPTY_PATH) < 0);
    CHECK(errno == ENOENT);
    CHECK(!close(script));

    int pid = fork();
    if (!pid) {
        syscall(SYS_execveat, dir, "privilege", args, NULL, 0);
        fail("directory exec", __LINE__);
    }
    wait_success(pid);
    pid = fork();
    if (!pid) {
        int fd = openat(dir, "privilege", O_PATH | O_CLOEXEC);
        CHECK(fd >= 0);
        char link[64];
        snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
        execv(link, args);
        fail("proc fd exec", __LINE__);
    }
    wait_success(pid);
    CHECK(!close(dir));

    pid = fork();
    if (!pid) {
        int fd = open("/bin/setid", O_RDONLY | O_CLOEXEC);
        CHECK(fd >= 0);
        char *const elevated[] = {"probe", "fd", NULL};
        syscall(SYS_execveat, fd, "", elevated, NULL, AT_EMPTY_PATH);
        fail("empty path exec", __LINE__);
    }
    wait_success(pid);

    pid = fork();
    if (!pid) {
        execl("/bin/script", "script", "arg", NULL);
        fail("script", __LINE__);
    }
    wait_success(pid);

    pid = fork();
    if (!pid) {
        execl("/bin/fixed", "fixed", NULL);
        fail("fixed", __LINE__);
    }
    wait_success(pid);
    puts("Linux clone and image loading passed");
}

static void run(const char *program, const char *mode)
{
    int pid = fork();
    CHECK(pid >= 0);

    if (pid == 0) {
        if (!strcmp(mode, "blocked")) {
            CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
        }

        if (!strcmp(mode, "setid")) {
            int fd = open("/data", O_RDONLY);
            CHECK(fd >= 0);

            char byte;
            CHECK(read(fd, &byte, 1) == 1 && byte == 'P');
            CHECK(dup2(fd, 17) == 17);
            CHECK(dup3(fd, 18, O_CLOEXEC) == 18);
            CHECK(!close(fd));
        }

        if (!strcmp(mode, "streams")) {
            prepare_streams();
        }
        if (!strcmp(mode, "worker")) {
            pthread_t thread;
            CHECK(!pthread_create(&thread, NULL, worker, NULL));
            CHECK(!pthread_join(thread, NULL));
            fail("worker returned", __LINE__);
        }

        char number[24];
        snprintf(number, sizeof number, "%d", getpid());

        execl(program, "probe", mode, number, NULL);
        fail("exec", __LINE__);
    }

    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(status == 0);

    CHECK(geteuid() == 1000);
    CHECK(!effective());
}

static void check_setid(void)
{
    char next;
    CHECK(read(17, &next, 1) == 1 && next == 'a');
    CHECK(!close(17));
    CHECK(fcntl(18, F_GETFD) == -1 && errno == EBADF);

    uid_t real;
    uid_t current;
    uid_t saved;

    CHECK(!getresuid(&real, &current, &saved));
    CHECK(real == 1000);
    CHECK(current == 0);
    CHECK(saved == 0);
    CHECK(getegid() == 42);
    CHECK(getauxval(AT_EUID) == 0);
    CHECK(getauxval(AT_EGID) == 42);
    CHECK(getauxval(AT_SECURE) == 1);

    /* access と AT_EACCESS は同じファイルを別の資格情報で検査する。 */
    CHECK(access("/secret", R_OK) < 0 && errno == EACCES);
    CHECK(!syscall(SYS_faccessat2, AT_FDCWD, "/secret", R_OK, AT_EACCESS));

    int fd = open("/secret", O_RDONLY);
    CHECK(fd >= 0);

    CHECK(!setgid(1000));
    CHECK(!setuid(1000));
    CHECK(setuid(0) < 0 && errno == EPERM);
    CHECK(open("/secret", O_RDONLY) < 0 && errno == EACCES);

    char byte;
    CHECK(read(fd, &byte, 1) == 1);
    CHECK(byte == 'X');
    CHECK(!close(fd));
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        process_clone();
        split_files();
        attributes();
        run("/bin/setid", "streams");
        run("/bin/setid", "worker");
        run("/bin/setid", "setid");
        run("/bin/setid", "blocked");
        run("/bin/filecap", "filecap");
        run("/bin/filecap", "blocked");
        exercise_loader();
        puts("Linux privileged exec passed");
        return 0;
    }

    if (argc == 2 && !strcmp(argv[1], "dropped-worker")) {
        CHECK(getuid() == 1234 && geteuid() == 1234);
        CHECK(!effective());
        CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
        CHECK(open("/secret", O_RDONLY) < 0 && errno == EACCES);
        puts("Linux worker privilege drop passed");
        return 0;
    }

    if (argc == 2 && !strcmp(argv[1], "loader")) {
        CHECK(geteuid() == 1000);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "fd")) {
        CHECK(geteuid() == 0);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "script mode")) {
        CHECK(!strcmp(argv[2], "/bin/script"));
        CHECK(!strcmp(argv[3], "arg"));
        CHECK(geteuid() == 1000);
        return 0;
    }

    CHECK(argc == 3);
    CHECK(getpid() == atoi(argv[2]));
    CHECK(!strcmp(argv[0], "probe"));

    if (!strcmp(argv[1], "streams")) {
        check_streams();
    } else if (!strcmp(argv[1], "worker")) {
        CHECK(geteuid() == 0);
        CHECK(syscall(SYS_gettid) == getpid());
        sigset_t blocked;
        CHECK(!sigprocmask(SIG_BLOCK, NULL, &blocked));
        CHECK(sigismember(&blocked, SIGUSR2));
        puts("Linux worker exec passed");
    } else if (!strcmp(argv[1], "setid")) {
        check_setid();
    } else if (!strcmp(argv[1], "filecap")) {
        CHECK(geteuid() == 1000);
        CHECK(effective() == (1U << 5));
        CHECK(getauxval(AT_SECURE) == 1);
    } else {
        CHECK(!strcmp(argv[1], "blocked"));
        CHECK(geteuid() == 1000);
        CHECK(getegid() == 1000);
        CHECK(!effective());
        CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    }

    return 0;
}
