#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { warm = 64, samples = 1000 };

static long long now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void pin(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    assert(!sched_setaffinity(0, sizeof set, &set));
}

static void take(int fd, int watch)
{
    if (watch) {
        struct pollfd p = {fd, POLLIN, 0};
        assert(poll(&p, 1, -1) == 1);
    }
    eventfd_t value;
    assert(!eventfd_read(fd, &value) && value == 1);
}

#define TIME(name, action) do { \
    long long start = 0; \
    for (int i = -warm; i < samples; ++i) { \
        if (!i) start = now(); \
        action; \
    } \
    printf("NS %s %s %lld\n", cpu ? "split" : "same", name, (now() - start) / samples); \
} while (0)

static void measure(int cpu)
{
    int a = eventfd(0, 0), b = eventfd(0, 0);
    assert(a >= 0 && b >= 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        pin(cpu);
        for (int mode = 0; mode < 2; ++mode) {
            for (int i = -warm; i < samples; ++i) {
                take(a, mode);
                assert(!eventfd_write(b, 1));
            }
        }
        _exit(0);
    }
    pin(0);
    TIME("self", assert(syscall(SYS_gettid) > 0));
    TIME("yield", assert(!sched_yield()));
    for (int mode = 0; mode < 2; ++mode) {
        TIME(mode ? "ready_poll" : "ready", {
            assert(!eventfd_write(b, 1));
            take(b, mode);
        });
    }
    for (int mode = 0; mode < 2; ++mode) {
        TIME(mode ? "ping_poll" : "ping", {
            assert(!eventfd_write(a, 1));
            take(b, mode);
        });
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
    close(a);
    close(b);
}

int main(void)
{
    assert(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    int fd = open("/dev/console", O_RDWR);
    assert(fd >= 0);
    for (int i = 0; i < 3; ++i) assert(dup2(fd, i) == i);
    cpu_set_t set;
    assert(!sched_getaffinity(0, sizeof set, &set));
    measure(0);
    if (CPU_ISSET(1, &set)) measure(1);
    puts("PRIMITIVES_DONE");
    fflush(stdout);
    reboot(RB_POWER_OFF);
}
