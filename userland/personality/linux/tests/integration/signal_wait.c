#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t caught;

static void alarm_handler(int number)
{
    caught = number;
}

/* 登録直前に配送された場合にも次の周期で起こす。待機には独立の上限を置く。 */
static void timer(int us)
{
    struct itimerval t = {.it_value.tv_usec = us, .it_interval.tv_usec = us};
    assert(!setitimer(ITIMER_REAL, &t, NULL));
}

int main(void)
{
    struct sigaction action = {.sa_handler = alarm_handler};
    sigemptyset(&action.sa_mask);
    assert(!sigaction(SIGALRM, &action, NULL));

    int parent = getppid();
    assert(parent > 0);
    timer(1000);
    for (int i = 0; i < 2000; ++i)
        assert(syscall(SYS_getppid) == parent);
    timer(0);
    assert(caught == SIGALRM);

    int word = 0;
    for (int bitset = 0; bitset <= 1; ++bitset) {
        struct timespec limit = {2, 0};
        if (bitset) {
            assert(!clock_gettime(CLOCK_MONOTONIC, &limit));
            limit.tv_sec += 2;
        }
        caught = 0;
        timer(10000);
        long rc = syscall(SYS_futex, &word, bitset ? 9 : 0, 0, &limit, NULL, ~0u);
        assert(rc == -1 && errno == EINTR && caught == SIGALRM);
        timer(0);
    }

    caught = 0;
    timer(10000);
    assert(poll(NULL, 0, 2000) == -1 && errno == EINTR && caught == SIGALRM);
    timer(0);
    puts("signal waits passed");
}
