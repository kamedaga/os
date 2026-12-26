// Run the same static executable on Linux and in the Linux personality.
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <poll.h>
#include <sched.h>
#include <fcntl.h>

enum { iterations = 10000 };
static pthread_barrier_t start;

struct sample {
    long number;
    long long begin, end;
};

static long long now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void *worker(void *arg)
{
    struct sample *s = arg;
    long number = s->number;
    long expected = syscall(number);
    assert(number == SYS_gettid ? expected > 0 : expected == 1000);
    for (int i = 0; i < 64; ++i) assert(syscall(number) == expected);
    pthread_barrier_wait(&start);
    s->begin = now();
    for (int i = 0; i < iterations; ++i) assert(syscall(number) == expected);
    s->end = now();
    return NULL;
}

static void measure(long number, int n)
{
    pthread_t threads[4];
    struct sample samples[4];
    assert(!pthread_barrier_init(&start, NULL, n));
    for (int i = 0; i < n; ++i) {
        samples[i].number = number;
        assert(!pthread_create(&threads[i], NULL, worker, &samples[i]));
    }
    for (int i = 0; i < n; ++i) assert(!pthread_join(threads[i], NULL));
    pthread_barrier_destroy(&start);
    long long begin = samples[0].begin, end = samples[0].end;
    for (int i = 1; i < n; ++i) {
        if (samples[i].begin < begin) begin = samples[i].begin;
        if (samples[i].end > end) end = samples[i].end;
    }
    printf("GATE %s %d %lld\n", number == SYS_gettid ? "gettid" : "getuid", n,
           (end - begin) / (iterations * n));
}


#define TEST(name, count, action) do { \
    long long begin = 0; \
    for (int i = -32; i < count; ++i) { \
        if (!i) begin = now(); \
        action; \
    } \
    printf("OP %s %lld\n", name, (now() - begin) / count); \
} while (0)

static void operations(void)
{
    int fds[2];
    char byte = 1;
    struct timespec t;
    TEST("getppid", 1000, assert(syscall(SYS_getppid) >= 0));
    TEST("clock", 2000, assert(!syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t)));
    TEST("yield", 1000, assert(!sched_yield()));
    TEST("map", 500, {
        void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(p != MAP_FAILED);
        *(volatile char *)p = byte;
        assert(!munmap(p, 4096));
    });
    TEST("pipe_create_close", 500, {
        assert(!pipe(fds));
        assert(!close(fds[0]) && !close(fds[1]));
    });
    assert(!pipe(fds));
    struct pollfd watch = {fds[0], POLLIN, 0};
    TEST("pipe_dup_close", 500, {
        int copy = dup(fds[0]);
        assert(copy >= 0 && !close(copy));
    });
    TEST("poll_empty", 1000, assert(!poll(&watch, 1, 0)));
    TEST("pipe_byte", 1000, {
        assert(write(fds[1], &byte, 1) == 1);
        assert(read(fds[0], &byte, 1) == 1 && byte == 1);
    });
    assert(!close(fds[0]) && !close(fds[1]));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int n = 1; n <= 4; n *= 2) {
        measure(SYS_gettid, n);
        measure(SYS_getuid, n);
    }
    operations();
    puts("BENCH_DONE");
    return 0;
}
