#include "memory_test.h"

static void start(struct scheduler *s, struct task *t, struct thread *th)
{
    assert(thread_create(th, t, t->object.owner, ALL_CPUS) == OK);
    assert(thread_start(sched_target(s, th), th) == DENIED);
    assert(thread_add_start(th) == OK);
    assert(thread_start(sched_target(s, th), th) == OK);
    thread_drop_start(th);
    assert(thread_start(sched_target(s, th), th) == BUSY);
}

static void finish_cpu(struct cpu *cpu, uint64_t now)
{
    uint64_t id;
    assert(sched_save(cpu, EXIT_THREAD, now, false, &id) == OK);
    assert(sched_saved(cpu, id) == OK);
    assert(sched_saved(cpu, id) == CLOSED);
}

static void lifetime(void)
{
    struct factory f;
    factory_root(&f, ROOM);
    struct task t;
    struct thread th;
    assert(task_create(&t, &f) == OK && !t.count && t.state == LIVE);
    assert(thread_create(&th, &t, &f, ALL_CPUS) == OK);
    assert(thread_context_access(&th));
    struct capability cap;
    assert(cap_create(&th.object, R_START, &cap) == OK);
    assert(!cap_drop(&cap));
    int result;
    assert(task_result(&t, &result) == OK && result == CANCELLED);
    assert(thread_create(&th, &t, &f, ALL_CPUS) == CLOSED);
    release_thread(&th);
    release_task(&t);
    check_empty(&f);
}

static void last_external_handle(void)
{
    struct factory f;
    struct task t;
    struct fd_entry slot;
    struct capability self, external;
    factory_root(&f, ROOM);
    assert(task_create(&t, &f) == OK);
    assert(fd_grow(&t.files, &f, &slot, 1) == OK);
    assert(cap_create(&t.object, R_SPAWN, &self) == OK);
    assert(fd_install(&t.files, 0, &self, 0) == OK);
    assert(cap_create(&t.object, R_SPAWN, &external) == OK);
    assert(!cap_drop(&external) && t.state == EXITED);
    uint32_t cursor = 0;
    assert(task_drain(&t, &cursor, &self) == OK && !cap_drop(&self));
    assert(task_drain(&t, &cursor, &self) == CLOSED);
    release_task(&t);
    check_empty(&f);
}

static void clone_and_replace(void)
{
    struct factory f;
    factory_root(&f, ROOM);
    struct scheduler s;
    struct cpu cpu[2];
    sched_init(&s, cpu, 2);
    struct task t, child, image;
    vm_setup();
    f.limit = TEST_BUDGET;
    struct address_space before, after, clone;
    assert(space_create(&before, &pool, &f, NULL, 0, NULL) == OK);
    assert(space_create(&clone, &pool, &f, NULL, 0, NULL) == OK);
    assert(space_create(&after, &pool, &f, NULL, 0, NULL) == OK);
    struct thread caller, sibling;
    struct fd_entry files[2], copies[2];
    struct capability cap;
    assert(task_create(&t, &f) == OK);
    assert(task_attach_space(&t, &before) == OK);
    struct vm_region region = { .address = BASE, .length = P, .private = true,
                                .protection = RW, .ceiling = RW };
    uint64_t va;
    assert(space_map(t.space, &region, 1, &va) == OK);
    *access_page(t.space, va, VM_WRITE) = 42;
    assert(fd_grow(&t.files, &f, files, 2) == OK);
    assert(cap_create(&t.object, R_EXEC, &cap) == OK);
    assert(fd_install(&t.files, 0, &cap, CLOEXEC) == OK);
    assert(cap_create(&f.object, R_USE, &cap) == OK);
    assert(fd_install(&t.files, 1, &cap, NO_INHERIT) == OK);
    uint64_t used = f.used.bytes;
    assert(task_clone(&child, &t, &f, &clone, copies, 1) == INVALID);
    assert(f.used.bytes == used);
    f.limit.bytes = used + sizeof child + sizeof copies + 4 * P;
    assert(task_clone(&child, &t, &f, &clone, copies, 2) == QUOTA);
    assert(f.used.bytes == used && !clone.task && !copies[0].cap.object);
    f.limit = TEST_BUDGET;
    assert(task_clone(&child, &t, &f, &clone, copies, 2) == OK);
    *access_page(child.space, va, VM_WRITE) = 8;
    assert(*access_page(t.space, va, VM_READ) == 42);
    assert(!child.count && copies[0].cap.object == &child.object && !copies[1].cap.object);
    assert(task_exit(&child, 0) == OK);
    assert(fd_close(&child.files, 0, &cap) == OK && !cap_drop(&cap));
    /* 終了結果の参照だけを残す。退去中の空間は保持し、退去が済み次第回収する。 */
    struct factory *last;
    int result;
    assert(fd_destroy(&child.files, &last) == OK && !last);
    clone.draining = 1;
    assert(task_reap(&child, &last) == BUSY && child.space == &clone && clone.task == &child);
    clone.draining = 0;
    assert(task_reap(&child, &last) == BUSY && !child.space);
    assert(task_result(&child, &result) == OK && result == 0);
    release_task(&child);

    assert(task_create(&image, &f) == OK);
    assert(task_attach_space(&image, &after) == OK);
    assert(fd_close(&t.files, 1, &cap) == OK && !cap_drop(&cap));
    assert(cap_create(&image.object, R_MAP | R_CONTROL, &cap) == OK);
    assert(fd_install(&t.files, 1, &cap, 0) == OK);
    start(&s, &t, &caller);
    start(&s, &t, &sibling);
    assert(sched_dispatch(&cpu[0], 0) == OK);
    assert(sched_dispatch(&cpu[1], 0) == OK);
    assert(task_replace_begin(&t, &image, 1, &caller) == OK);
    assert(task_replace_finish(&t, &image, &caller, true, NULL) == BUSY);
    uint64_t id;
    assert(sched_save(&cpu[1], STOP, 2, false, &id) == OK);
    assert(sched_saved(&cpu[1], id) == OK);
    assert(fd_close(&t.files, 1, &cap) == OK);
    assert(fd_install(&t.files, 1, &cap, 0) == OK);
    assert(task_replace_finish(&t, &image, &caller, true, NULL) == BAD_FD);
    assert(task_replace_finish(&t, &image, &caller, false, NULL) == OK);
    assert(sched_wake(sched_target(&s, &sibling), &sibling) == OK);
    assert(t.space == &before && files[0].cap.object && image.state == LIVE);
    assert(task_replace_begin(&t, &image, 1, &caller) == OK);
    /* 追加の課金が一切できなくても、準備を終えた交換は完了する。 */
    f.limit = f.used;
    assert(task_replace_finish(&t, &image, &caller, true, NULL) == OK);
    assert(t.space == &after && image.space == &before && sibling.state == DEAD);
    assert(!files[0].cap.object && !files[1].cap.object);
    assert(!t.handles && !image.handles && t.object.refs == 1 && image.object.refs == 1);
    assert(task_exit(&t, 23) == OK);
    assert(task_result(&t, &result) == AGAIN);
    finish_cpu(&cpu[0], 10);
    assert(task_result(&t, &result) == OK && result == 23);
    assert(task_result(&t, &result) == OK && result == 23);
    assert(t.user_ns == 12 && t.count == 0);
    release_thread(&caller);
    release_thread(&sibling);
    release_task(&t);
    release_task(&image);
    check_empty(&f);
    vm_teardown();
}

static void scheduling(void)
{
    struct scheduler s;
    struct cpu cpus[65];
    sched_init(&s, cpus, 65);
    struct factory f;
    struct task t;
    struct thread a, b, c;
    factory_root(&f, ROOM);
    assert(task_create(&t, &f) == OK);
    const uint64_t mask[] = {0, 1};
    assert(thread_create(&c, &t, &f, (struct affinity){mask, 2}) == OK);
    assert(thread_add_start(&c) == OK && thread_start(sched_target(&s, &c), &c) == OK);
    thread_drop_start(&c);
    assert(c.cpu == &cpus[64] && sched_migrate(&c, cpus) == INVALID);
    start(&s, &t, &a);
    start(&s, &t, &b);
    assert(sched_migrate(&b, &cpus[0]) == OK && cpus[0].head == &a);
    assert(sched_dispatch(cpus, 0) == OK && cpus[0].current == &a);
    assert(sched_deadline(cpus, &cpus->deadlines) == QUANTUM_NS);
    assert(!sched_due(cpus, QUANTUM_NS - 1));
    assert(sched_due(cpus, QUANTUM_NS));
    /* 量子の終端が表現範囲外なら小さい時刻へ折り返さない。 */
    struct cpu late = *cpus;
    late.slice_start = UINT64_MAX - QUANTUM_NS + 1;
    assert(sched_deadline(&late, &late.deadlines) == UINT64_MAX && !sched_due(&late, UINT64_MAX));
    assert(sched_weight(&a, 2048, 2, false) == OK);
    assert(sched_account(cpus, 3, true) == OK && a.remainder == 1024);
    assert(sched_account(cpus, 4, true) == OK && a.vruntime == 3);
    assert(sched_account(cpus, 3, true) == INVALID);
    assert(sched_account(cpus, UINT64_MAX, true) == LIMIT);
    uint64_t id;
    assert(sched_save(cpus, PREEMPT, 4, true, &id) == OK);
    assert(sched_migrate(&a, &cpus[1]) == BUSY);
    assert(sched_saved(cpus, id) == OK);
    assert(sched_dispatch(cpus, 4) == OK && cpus[0].current == &b);
    assert(sched_save(cpus, YIELD, 4, false, &id) == OK);
    assert(sched_saved(cpus, id) == OK);
    assert(sched_dispatch(cpus, 4) == OK && cpus[0].current == &a);
    cpus[1].baseline = 42;
    struct cpu *source = sched_donor(&s, &cpus[1], (struct affinity){0});
    assert(source == cpus && sched_candidate(source, &cpus[1]) == &b);
    const uint64_t skip_first = 1;
    assert(sched_donor(&s, &cpus[1], (struct affinity){&skip_first, 1}) == &cpus[64]);
    assert(!sched_candidate(&cpus[64], &cpus[1]));
    assert(sched_steal(source, &cpus[1], &b) == OK && b.vruntime == 42);
    assert(sched_deadline(cpus, &cpus->deadlines) == UINT64_MAX);
    assert(sched_steal(source, &cpus[1], &b) == AGAIN);
    assert(thread_stop(&b, true) == OK && thread_context_access(&b));
    assert(sched_wake(sched_target(&s, &b), &b) == BUSY);
    assert(thread_stop(&b, false) == OK && sched_wake(sched_target(&s, &b), &b) == OK);
    assert(task_exit(&t, 7) == OK);
    assert(t.state == EXITING && t.count == 1);
    finish_cpu(cpus, 8);
    assert(t.user_ns == 6 && t.kernel_ns == 2);
    release_thread(&a);
    release_thread(&b);
    release_thread(&c);
    release_task(&t);
    check_empty(&f);
}

static void nested_interrupts(void)
{
    struct scheduler s;
    struct cpu cpu;
    struct factory f;
    struct task t;
    struct thread th;
    uint64_t id;
    factory_root(&f, ROOM);
    sched_init(&s, &cpu, 1);
    assert(task_create(&t, &f) == OK);
    start(&s, &t, &th);
    assert(sched_dispatch(&cpu, 3) == OK);
    assert(sched_irq_enter(&cpu, 5, false) == OK);
    assert(sched_irq_enter(&cpu, 6, true) == OK);
    assert(sched_save(&cpu, PREEMPT, 7, true, &id) == BUSY);
    assert(sched_irq_leave(&cpu, 8) == OK);
    assert(sched_irq_leave(&cpu, 10) == OK);
    assert(sched_irq_leave(&cpu, 11) == INVALID);
    assert(task_exit(&t, 0) == OK);
    assert(sched_save(&cpu, EXIT_THREAD, 12, true, &id) == OK);
    assert(sched_saved(&cpu, id) == OK);
    assert(t.user_ns == 2 && t.kernel_ns == 2 && cpu.irq_ns == 5 && cpu.idle_ns == 3);
    assert(t.user_ns + t.kernel_ns + cpu.irq_ns + cpu.idle_ns == 12);
    release_thread(&th);
    release_task(&t);
    check_empty(&f);
}

static void pending_signals(void)
{
    struct signal_queue q = {0};
    uint64_t value = 77;
    assert(signal_post(&q, 0, 1) == INVALID && signal_post(&q, 65, 1) == INVALID);
    assert(signal_remove(&q, UINT64_MAX, &value) == INVALID && value == 77);
    for (unsigned i = 1; i <= 64; ++i) {
        assert(signal_post(&q, i, 100 + i) == OK);
        assert(signal_post(&q, i, 0) == LIMIT);
    }
    assert(!signal_visible(&q, UINT64_MAX));
    for (unsigned i = 64; i > 0; --i) {
        uint64_t bit = UINT64_C(1) << (i - 1);
        assert(signal_visible(&q, ~bit) == bit);
        assert(signal_remove(&q, i, &value) == OK && value == 100 + i);
        assert(signal_remove(&q, i, &value) == AGAIN && value == 100 + i);
        assert(!signal_visible(&q, ~bit));
    }
    assert(!signal_visible(&q, 0));
}

int main(void)
{
    test_resources();
    pending_signals();
    lifetime();
    last_external_handle();
    clone_and_replace();
    scheduling();
    nested_interrupts();
    test_orders();
    puts("Phase 1 core tests passed");
    test_memory();
    test_channels();
    test_syscall();
    test_parallel();
}
