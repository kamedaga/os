#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* Run in LPR: one wake must release exactly one of several registered waits.
 * Keep the word unchanged so no waiter can escape by observing EAGAIN. */
enum { THREADS = 8, ROUNDS = 20 };
static _Atomic unsigned word, done;
static pthread_barrier_t begin, end;
static unsigned private_flag;
static void *worker(void *unused)
{
    (void)unused;
    for (unsigned round = 0; round < ROUNDS; ++round) {
        pthread_barrier_wait(&begin);
        long result;
        do {
            struct timespec timeout = {.tv_sec = 5};
            result = syscall(SYS_futex, &word, private_flag, 0, &timeout, 0, 0);
        } while (result < 0 && errno == EINTR);
        assert(result == 0);
        atomic_fetch_add(&done, 1);
        pthread_barrier_wait(&end);
    }
    return NULL;
}
int main(void)
{
    alarm(30);
    for (unsigned mode = 0; mode < 2; ++mode) {
        private_flag = mode ? 128 : 0;
        pthread_t threads[THREADS];
        assert(!pthread_barrier_init(&begin, NULL, THREADS + 1));
        assert(!pthread_barrier_init(&end, NULL, THREADS + 1));
        for (unsigned i = 0; i < THREADS; ++i)
            assert(!pthread_create(&threads[i], NULL, worker, NULL));
        for (unsigned round = 0; round < ROUNDS; ++round) {
            atomic_store(&done, 0);
            pthread_barrier_wait(&begin);
            assert(syscall(SYS_futex, &word, 1 | private_flag, 0, 0, 0, 0) == 0);
            for (unsigned i = 0; i < THREADS; ++i) {
                long woke;
                do {
                    woke = syscall(SYS_futex, &word, 1 | private_flag, 1, 0, 0, 0);
                    assert(woke == 0 || woke == 1);
                    if (!woke) usleep(100);
                } while (!woke);
                while (atomic_load(&done) < i + 1) usleep(100);
                assert(atomic_load(&done) == i + 1);
            }
            pthread_barrier_wait(&end);
            assert(syscall(SYS_futex, &word, 1 | private_flag, INT_MAX, 0, 0, 0) == 0);
            assert(atomic_load(&word) == 0);
        }
        for (unsigned i = 0; i < THREADS; ++i) assert(!pthread_join(threads[i], NULL));
        assert(!pthread_barrier_destroy(&begin));
        assert(!pthread_barrier_destroy(&end));
    }
    puts("FUTEX_WAKE_SINGLE_PASS private/shared, 8 waiters, 40 rounds, exact counts, no stranded waiter");
    return 0;
}
