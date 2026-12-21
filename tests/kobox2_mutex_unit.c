/* SPDX-License-Identifier: MIT */
/* Exercise the adapter's real mutex with Linux futexes standing in for native
 * syscalls, including unlock between waiter publication and kernel entry. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "kobox2_invoke.h"
#include "../userland/kobox2_adapter/runtime_native.c"

void ph_lock(atomic_uint *lock);
void ph_unlock(atomic_uint *lock);
static atomic_uint lock_word, waits, wakes, delay_wait, entered_wait;
static unsigned protected_count;

static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *in,
                        uint64_t size, void *out, uint64_t capacity)
{
    assert(group == PACHA_SYS_FUTEX && fd == PACHA_NO_FD && !out && !capacity);
    if (op == PACHA_FUTEX_WAKE) {
        const struct pacha_wake *wake = in;
        assert(size == sizeof *wake && wake->limit == UINT32_MAX);
        atomic_fetch_add(&wakes, 1);
        return syscall(SYS_futex, (void *)wake->address, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
    }
    const struct pacha_futex_wait *wait = in;
    assert(op == PACHA_FUTEX_WAIT && size == sizeof *wait && wait->deadline == PACHA_FOREVER);
    atomic_fetch_add(&waits, 1);
    atomic_store(&entered_wait, 1);
    while (atomic_load(&delay_wait)) sched_yield();
    long rc = syscall(SYS_futex, (void *)wait->address, FUTEX_WAIT_PRIVATE,
                      wait->expected, NULL, NULL, 0);
    if (rc == -1 && errno == EAGAIN) return PACHA_AGAIN;
    assert(rc == 0);
    return rc;
}

static void *increment(void *iterations) {
    for (uintptr_t i = 0; i < (uintptr_t)iterations; ++i) {
        ph_lock(&lock_word);
        unsigned previous = protected_count;
        if ((i & 127) == 0) sched_yield();
        protected_count = previous + 1;
        ph_unlock(&lock_word);
    }
    return NULL;
}

int main(void) {
    /* An uncontended lock must not enter the kernel. */
    increment((void *)(uintptr_t)10000);
    assert(protected_count == 10000);
    assert(atomic_load(&wakes) == 0 && atomic_load(&waits) == 0);

    /* The owner releases before the wait syscall can check its expected value.
     * The waiter must retry, not sleep through that wake. */
    pthread_t thread;
    atomic_store(&delay_wait, 1);
    ph_lock(&lock_word);
    assert(pthread_create(&thread, NULL, increment, (void *)(uintptr_t)1) == 0);
    while (!atomic_load(&entered_wait)) sched_yield();
    ph_unlock(&lock_word);
    atomic_store(&delay_wait, 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(protected_count == 10001 && atomic_load(&wakes) != 0);

    /* Multiple sleepers must keep receiving wakeups even when a new fast-path
     * owner acquires the mutex before an already-woken waiter. */
    pthread_t workers[6];
    for (unsigned i = 0; i < 6; ++i)
        assert(pthread_create(&workers[i], NULL, increment, (void *)(uintptr_t)40000) == 0);
    for (unsigned i = 0; i < 6; ++i) assert(pthread_join(workers[i], NULL) == 0);
    assert(protected_count == 250001 && atomic_load(&lock_word) == 0);
    puts("kobox2 adapter mutex: PASS");
}
