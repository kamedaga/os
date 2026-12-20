#ifndef PACHA_TEST_H
#define PACHA_TEST_H
#include "execution.h"
#include <assert.h>
#include <stdio.h>

#define ROOM ((struct budget){ 65536, 128 })
#define ALL_CPUS ((struct affinity){ &all_cpus, 1 })
static const uint64_t all_cpus = UINT64_MAX;

static inline void release_task(struct task *task)
{
    struct factory *last;
    assert(task->state == EXITED);
    if (task->files.count)
        assert(fd_destroy(&task->files, &last) == OK && !last);
    assert(object_put(&task->object));
    assert(task_reap(task, &last) == OK && !last);
}

static inline void release_thread(struct thread *th)
{
    struct factory *last;
    assert(th->state == DEAD);
    assert(object_put(&th->object));
    assert(thread_reap(th, &last) == OK && !last);
}

static inline void check_empty(struct factory *f)
{
    assert(f->object.refs == 1 && f->users == 1);
    assert(!f->used.bytes && !f->used.pages && !f->pending.bytes && !f->pending.pages);
    assert(!f->delegated.bytes && !f->delegated.pages && !f->first_child);
}

void test_channel_races(struct thread *);
void test_syscall(void);
struct sys_context;
void test_devices(struct sys_context *);
void test_channels(void);
void test_memory(void);
void test_resources(void);
void test_orders(void);
void test_parallel(void);
#endif
