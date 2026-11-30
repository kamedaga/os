// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

enum {
    FUTEX_LOCK_PI = 6,
    FUTEX_UNLOCK_PI = 7,
    FUTEX_TRYLOCK_PI = 8,
    FUTEX_PRIVATE_FLAG = 128,
    PI_OWNER_MASK = 0x3fffffff,
    PI_WAITERS = 0x80000000u,
};

static _Atomic uint32_t word;
static _Atomic int result;

static long pi(int command)
{
    return syscall(SYS_futex, &word, command | FUTEX_PRIVATE_FLAG, 0, 0, 0, 0);
}

static void *worker(void *unused)
{
    (void)unused;
    if (pi(FUTEX_TRYLOCK_PI) != -1 || errno != EAGAIN) {
        atomic_store(&result, errno ? errno : EINVAL);
        return NULL;
    }
    if (pi(FUTEX_LOCK_PI) || (atomic_load(&word) & PI_OWNER_MASK) != (uint32_t)gettid() ||
            pi(FUTEX_UNLOCK_PI)) {
        atomic_store(&result, errno ? errno : EINVAL);
        return NULL;
    }
    atomic_store(&result, -1);
    return NULL;
}

static int run(void)
{
    /* An uncontended kernel acquisition and a userspace fast-path acquire
     * must publish the same guest TID, including for the process leader. */
    const uint32_t tid = (uint32_t)gettid();
    if (pi(FUTEX_LOCK_PI) || atomic_load(&word) != tid || pi(FUTEX_UNLOCK_PI))
        return 1;
    atomic_store(&word, tid);

    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL)) return 2;
    for (unsigned i = 0; i < 3000 && !(atomic_load(&word) & PI_WAITERS); ++i) {
        if (atomic_load(&result) > 0) return 3;
        usleep(1000);
    }
    if (!(atomic_load(&word) & PI_WAITERS) || pi(FUTEX_UNLOCK_PI)) return 4;
    if (pthread_join(thread, NULL) || atomic_load(&result) != -1 || atomic_load(&word))
        return 5;
    return 0;
}

int main(void)
{
    const int status = run();
    printf("FUTEX_PI_TID %s status=%d errno=%d worker_errno=%d\n",
        status ? "FAIL" : "PASS", status, errno, atomic_load(&result));
    if (getpid() == 1) {
        FILE *out = fopen("/futex-pi-result", "w");
        if (out) {
            fprintf(out, "FUTEX_PI_TID %s status=%d errno=%d worker_errno=%d\n",
                status ? "FAIL" : "PASS", status, errno, atomic_load(&result));
            fflush(out);
            fsync(fileno(out));
            fclose(out);
            sync();
        }
        for (;;) pause();
    }
    return status;
}
