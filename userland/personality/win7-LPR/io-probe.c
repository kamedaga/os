#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

struct delayed_event {
    int fd;
    int write;
    uint64_t value;
};

static void *delayed_event_io(void *arg)
{
    struct delayed_event *event = arg;
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return (void *)1;
    do {
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return (void *)1;
    } while ((now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec < 40000000);
    ssize_t result = event->write ? write(event->fd, &event->value, sizeof(event->value)) :
                                   read(event->fd, &event->value, sizeof(event->value));
    return result == sizeof(event->value) ? NULL : (void *)1;
}

static int eventfd_probe(void)
{
    int fd = eventfd(0, 0), peer = dup(fd);
    if (fd < 0 || peer < 0) return 1;
    pthread_t thread;
    void *failure;
    uint64_t value;
    struct delayed_event event = {.fd = peer, .write = 1, .value = 7};
    if (pthread_create(&thread, NULL, delayed_event_io, &event)) return 2;
    if (read(fd, &value, sizeof(value)) != sizeof(value) || value != 7) return 3;
    if (pthread_join(thread, &failure) || failure) return 4;

    value = UINT64_MAX - 1;
    if (write(fd, &value, sizeof(value)) != sizeof(value)) return 5;
    struct pollfd pfd = {.fd = fd, .events = POLLOUT};
    if (poll(&pfd, 1, 0) != 0) return 6;
    event = (struct delayed_event){.fd = peer};
    if (pthread_create(&thread, NULL, delayed_event_io, &event)) return 7;
    uint64_t increment = 1;
    if (write(fd, &increment, sizeof(increment)) != sizeof(increment)) return 8;
    if (pthread_join(thread, &failure) || failure || event.value != UINT64_MAX - 1) return 9;
    if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLOUT)) return 10;
    if (fcntl(peer, F_SETFL, O_NONBLOCK) ||
        read(fd, &value, sizeof(value)) != sizeof(value) || value != 1 ||
        read(fd, &value, sizeof(value)) != -1 || errno != EAGAIN) return 11;

    value = UINT64_MAX - 2;
    if (write(fd, &value, sizeof(value)) != sizeof(value)) return 12;
    increment = 2;
    if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLOUT) ||
        write(fd, &increment, sizeof(increment)) != -1 || errno != EAGAIN) return 13;
    if (fcntl(fd, F_SETFL, 0)) return 14;
    event = (struct delayed_event){.fd = peer};
    if (pthread_create(&thread, NULL, delayed_event_io, &event)) return 15;
    if (write(fd, &increment, sizeof(increment)) != sizeof(increment) ||
        pthread_join(thread, &failure) || failure || event.value != UINT64_MAX - 2 ||
        read(fd, &value, sizeof(value)) != sizeof(value) || value != increment) return 16;
    close(peer);
    close(fd);
    return 0;
}

static int affinity_probe(void)
{
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) || !CPU_COUNT(&mask)) return 1;
    if (syscall(SYS_sched_getaffinity, INT_MAX, sizeof(mask), &mask) != -1 || errno != ESRCH) return 2;
    cpu_set_t by_pid;
    CPU_ZERO(&by_pid);
    if (syscall(SYS_gettid) != getpid() ||
        sched_getaffinity(getpid(), sizeof(by_pid), &by_pid) || !CPU_EQUAL(&mask, &by_pid)) return 3;
    return 0;
}

static volatile sig_atomic_t pipe_signals;

static void pipe_signal(int sig)
{
    (void)sig;
    ++pipe_signals;
}

struct pipe_writer {
    int fd;
    pthread_t reader;
};

static void *interrupt_pipe_read(void *args)
{
    const struct pipe_writer *writer = args;
    if (poll(NULL, 0, 80) || pthread_kill(writer->reader, SIGUSR1) ||
        poll(NULL, 0, 80) || write(writer->fd, "r", 1) != 1) return (void *)1;
    return NULL;
}

static int pipe_probe(void)
{
    int ends[2];
    char bytes[PIPE_BUF] = {0};
    if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) || fcntl(ends[0], F_GETFD) != FD_CLOEXEC ||
        !(fcntl(ends[1], F_GETFL) & O_NONBLOCK) || fcntl(ends[0], F_GETPIPE_SZ) < PIPE_BUF) return 1;
    if (read(ends[0], bytes, 1) != -1 || errno != EAGAIN) return 2;
    struct iovec output[] = {{.iov_base = "abc", .iov_len = 3}, {.iov_base = "def", .iov_len = 3}};
    if (writev(ends[1], output, 2) != 6 || write(ends[1], "g", 1) != 1) return 3;
    int available;
    struct iovec input[] = {{.iov_base = bytes, .iov_len = 2}, {.iov_base = bytes + 2, .iov_len = 9}};
    if (ioctl(ends[0], FIONREAD, &available) || available != 7 || readv(ends[0], input, 2) != 7 ||
        __builtin_memcmp(bytes, "abcdefg", 7)) return 4;

    int queued = 0;
    while (queued < 1024 * 1024 && write(ends[1], bytes, sizeof(bytes)) == sizeof(bytes))
        queued += sizeof(bytes);
    if (!queued || errno != EAGAIN || ioctl(ends[0], FIONREAD, &available) || available != queued)
        return 5;
    struct pollfd write_ready = {.fd = ends[1], .events = POLLOUT};
    if (poll(&write_ready, 1, 0) != 0 || read(ends[0], bytes, sizeof(bytes)) != sizeof(bytes) ||
        poll(&write_ready, 1, 0) != 1 || !(write_ready.revents & POLLOUT)) return 6;
    if (signal(SIGPIPE, pipe_signal) == SIG_ERR || close(ends[0]) ||
        poll(&write_ready, 1, 0) != 1 || !(write_ready.revents & POLLERR) ||
        write(ends[1], "x", 1) != -1 || errno != EPIPE || pipe_signals != 1 ||
        close(ends[1])) return 7;

    if (pipe(ends)) return 8;
    for (unsigned restart = 0; restart < 2; ++restart) {
        struct sigaction action = {.sa_handler = pipe_signal, .sa_flags = restart ? SA_RESTART : 0};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL)) return 9;
        struct pipe_writer writer = {.fd = ends[1], .reader = pthread_self()};
        pthread_t worker;
        if (pthread_create(&worker, NULL, interrupt_pipe_read, &writer)) return 10;
        ssize_t result = read(ends[0], bytes, 1);
        if (!restart) {
            if (result != -1 || errno != EINTR) return 11;
            result = read(ends[0], bytes, 1);
        }
        void *failure;
        if (result != 1 || bytes[0] != 'r' || pthread_join(worker, &failure) || failure ||
            pipe_signals != 2 + restart) return 12;
    }
    struct pollfd read_ready = {.fd = ends[0], .events = POLLIN};
    if (close(ends[1]) || poll(&read_ready, 1, 1000) != 1 ||
        !(read_ready.revents & POLLHUP) || read(ends[0], bytes, 1) != 0 || close(ends[0])) return 13;
    return 0;
}

struct wait_interrupt {
    pthread_t target;
    int event;
    uint32_t futex;
};

static void *interrupt_wait(void *opaque)
{
    struct wait_interrupt *wait = opaque;
    if (poll(NULL, 0, 100) || pthread_kill(wait->target, SIGUSR1) || poll(NULL, 0, 100))
        return (void *)1;
    if (wait->event >= 0) return (void *)(uintptr_t)(eventfd_write(wait->event, 17) != 0);
    __atomic_store_n(&wait->futex, 1, __ATOMIC_RELEASE);
    return (void *)(uintptr_t)(syscall(SYS_futex, &wait->futex, FUTEX_WAKE_PRIVATE, 1) < 0);
}

static int blocking_signal_probe(void)
{
    for (unsigned test = 0; test < 5; ++test) {
        bool use_eventfd = test < 2, timed = test == 4, restart = test & 1 || timed;
        struct sigaction action = {.sa_handler = pipe_signal, .sa_flags = restart ? SA_RESTART : 0};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL)) return 1;
        struct wait_interrupt wait = {
            .target = pthread_self(), .event = use_eventfd ? eventfd(0, 0) : -1,
        };
        if (use_eventfd && wait.event < 0) return 2;
        pthread_t sender;
        if (pthread_create(&sender, NULL, interrupt_wait, &wait)) return 3;
        uint64_t value = 0;
        struct timespec timeout = {.tv_sec = 3};
        sig_atomic_t received = pipe_signals;
        long result = use_eventfd ? read(wait.event, &value, sizeof(value)) :
            syscall(SYS_futex, &wait.futex, FUTEX_WAIT_PRIVATE, 0, timed ? &timeout : NULL);
        int error = errno;
        void *failure;
        if (pthread_join(sender, &failure) || failure) return 4;
        if (use_eventfd) close(wait.event);
        if (pipe_signals != received + 1) return 5;
        if (!restart || timed) {
            if (result != -1 || error != EINTR) return 10 + test;
        } else if (use_eventfd ? result != sizeof(value) || value != 17 : result != 0) {
            return 10 + test;
        }
    }
    return 0;
}

static int masked_ppoll_probe(void)
{
    sigset_t saved, temporary, current;
    sigemptyset(&saved);
    sigaddset(&saved, SIGUSR1);
    sigemptyset(&temporary);
    struct sigaction action = {.sa_handler = pipe_signal, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL) || sigprocmask(SIG_BLOCK, &saved, NULL)) return 1;
    sig_atomic_t deliveries = pipe_signals;
    if (raise(SIGUSR1) || pipe_signals != deliveries) return 2;
    struct timespec timeout = {.tv_sec = 1};
    if (ppoll(NULL, 0, &timeout, &temporary) != -1 || errno != EINTR || pipe_signals != deliveries + 1 ||
        sigprocmask(SIG_SETMASK, NULL, &current) || !sigismember(&current, SIGUSR1)) return 3;

    timeout = (struct timespec){0};
    if (raise(SIGUSR1) || ppoll(NULL, 0, &timeout, &temporary) != -1 || errno != EINTR ||
        pipe_signals != deliveries + 2) return 6;
    timeout = (struct timespec){.tv_nsec = 30000000};
    uint64_t mask = 0;
    if (syscall(SYS_ppoll, NULL, 0, &timeout, &mask, 8) != 0 || timeout.tv_sec || timeout.tv_nsec)
        return 4;
    if (sigprocmask(SIG_UNBLOCK, &saved, NULL)) return 5;
    return 0;
}

static int terminal_output_probe(const struct termios *saved)
{
    struct termios flags = *saved;
    flags.c_oflag = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &flags)) return 9;
    static const char raw[] = "\rraw-A\nB\r\n";
    bool ok = write(STDOUT_FILENO, raw, sizeof(raw) - 1) == sizeof(raw) - 1;
    flags.c_oflag = OPOST | ONLCR;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &flags)) ok = false;
    static const char cooked[] = "cooked-A\nB\n";
    if (write(STDOUT_FILENO, cooked, sizeof(cooked) - 1) != sizeof(cooked) - 1) ok = false;
    if (tcsetattr(STDIN_FILENO, TCSANOW, saved)) ok = false;
    return ok ? 0 : 10;
}

static int terminal_child(void)
{
    struct termios term;
    if (tcgetattr(STDIN_FILENO, &term) || (term.c_lflag & (ICANON | ECHO | ISIG)) ||
        term.c_cc[VMIN] != 2 || term.c_cc[VTIME] != 2) return 1;
    puts("raw input: type a and b, without Enter");
    fflush(stdout);
    char bytes[4];
    if (read(STDIN_FILENO, bytes, sizeof(bytes)) != 2 || memcmp(bytes, "ab", 2)) return 2;
    term.c_cc[VMIN] = 0;
    term.c_cc[VTIME] = 1;
    return tcsetattr(STDIN_FILENO, TCSADRAIN, &term) != 0;
}

static int terminal_probe(void)
{
    struct termios old;
    if (tcgetattr(STDIN_FILENO, &old)) return 1;
    struct termios raw = old;
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 2;
    raw.c_cc[VTIME] = 2;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw)) return 2;
    pid_t child = fork();
    if (!child) {
        struct termios inherited;
        if (tcgetattr(STDIN_FILENO, &inherited) || inherited.c_lflag != raw.c_lflag) _exit(3);
        char *args[] = {"io-probe", "term-child", NULL};
        execve("/io-probe.elf", args, NULL);
        _exit(4);
    }
    int status = 0;
    int result = child < 0 || waitpid(child, &status, 0) != child ? 5 :
        !WIFEXITED(status) ? 6 : WEXITSTATUS(status);
    if (!result) {
        char byte;
        struct termios current;
        struct timespec start, finish;
        if (tcgetattr(STDIN_FILENO, &current) || current.c_cc[VMIN] || current.c_cc[VTIME] != 1 ||
            clock_gettime(CLOCK_MONOTONIC, &start) || read(STDIN_FILENO, &byte, 1) != 0 ||
            clock_gettime(CLOCK_MONOTONIC, &finish) ||
            (finish.tv_sec - start.tv_sec) * 1000 + (finish.tv_nsec - start.tv_nsec) / 1000000 < 80)
            result = 7;
    }
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &old) && !result) result = 8;
    if (!result) result = terminal_output_probe(&old);
    printf("terminal settings across fork and exec, VMIN and VTIME: %d\n", result);
    return result;
}

static int socket_probe(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server = {
        .sin_family = AF_INET, .sin_port = htons(6000), .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    if (fd < 0 || connect(fd, (const struct sockaddr *)&server, sizeof(server))) return 1;
    char byte;
    if (recv(fd, &byte, 1, MSG_DONTWAIT) != -1 || errno != EAGAIN) return 2;
    if (fcntl(fd, F_GETFL) & O_NONBLOCK) return 3;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) ||
        recv(fd, &byte, 1, 0) != -1 || errno != EAGAIN) return 4;
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "term")) return terminal_probe();
    if (argc == 2 && !strcmp(argv[1], "term-child")) return terminal_child();
    if (argc == 2 && !strcmp(argv[1], "stdin")) {
        char buffer[128];
        ssize_t size;
        while ((size = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0)
            if (write(STDOUT_FILENO, buffer, size) != size) return 1;
        return size < 0;
    }
    int pipe = pipe_probe();
    printf("pipe, poll, vectored I/O and signal restart: %d\n", pipe);
    if (pipe) return 50 + pipe;
    int rc = eventfd_probe();
    printf("eventfd: %d\n", rc);
    if (rc) return 10 + rc;
    rc = blocking_signal_probe();
    printf("eventfd and futex EINTR, SA_RESTART and timed wait: %d\n", rc);
    if (rc) return 80 + rc;
    rc = masked_ppoll_probe();
    printf("ppoll mask, EINTR and timeout writeback: %d\n", rc);
    if (rc) return 100 + rc;
    rc = affinity_probe();
    printf("affinity: %d\n", rc);
    if (rc) return 30 + rc;
    rc = socket_probe();
    printf("socket: %d\n", rc);
    return rc ? 40 + rc : 0;
}
