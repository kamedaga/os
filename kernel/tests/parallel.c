#define _POSIX_C_SOURCE 200809L
#include "api.h"
#include "memory_test.h"
#include "parallel.h"
#include <pthread.h>

enum { CPUS = 4, ROUNDS = 500 };
static _Alignas(64) struct participation members[CPUS];
static struct publication graph = {.members = members, .count = CPUS};
static struct cpu cpus[CPUS];
static struct scheduler scheduler;
static pthread_barrier_t barrier;

static void synchronize(void)
{
    int error = pthread_barrier_wait(&barrier);
    assert(!error || error == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void start(struct thread *th, struct task *task, struct cpu *cpu)
{
    assert(thread_create(th, task, &owner, ALL_CPUS) == OK);
    assert(thread_add_start(th) == OK && thread_start(cpu, th) == OK);
    thread_drop_start(th);
}

static void stop(struct thread *th)
{
    struct cpu *cpu = th->cpu;
    uint64_t id;
    assert(thread_exit(th, 0) == OK);
    assert(sched_save(cpu, EXIT_THREAD, ROUNDS + 1, true, &id) == OK);
    assert(sched_saved(cpu, id) == OK);
    release_thread(th);
}

static int results[CPUS];

static void *compete(void *arg)
{
    struct cpu *idle = arg;
    for (unsigned i = 0; i < ROUNDS; ++i) {
        synchronize();
        parallel_enter(&graph, idle->id);
        results[idle->id] = steal_ready(cpus, idle);
        parallel_leave(&graph, idle->id);
        synchronize();
    }
    return NULL;
}

/* 先頭を選んだ直後に残りのCPUが同じ候補を取得してよい。実行と移動の成功は
 * 合計一回だけ。移動先は再選択し、元CPUに古い実行権が残っていないことも調べる。 */
static void ownership(void)
{
    struct task task;
    struct thread th;
    sched_init(&scheduler, cpus, CPUS);
    assert(task_create(&task, &owner) == OK);
    start(&th, &task, cpus);
    assert(!pthread_barrier_init(&barrier, NULL, CPUS));
    pthread_t peers[CPUS - 1];
    for (unsigned i = 1; i < CPUS; ++i)
        assert(!pthread_create(&peers[i - 1], NULL, compete, &cpus[i]));
    for (unsigned i = 0; i < ROUNDS; ++i) {
        synchronize();
        parallel_enter(&graph, 0);
        results[0] = dispatch_ready(cpus, i);
        parallel_leave(&graph, 0);
        synchronize();
        unsigned wins = 0;
        for (unsigned j = 0; j < CPUS; ++j) {
            assert(results[j] == OK || results[j] == AGAIN || results[j] == BUSY);
            if (results[j] == OK) {
                assert(th.cpu == &cpus[j]);
                ++wins;
            } else {
                assert(!cpus[j].current && !cpus[j].head && !cpus[j].queued);
            }
        }
        assert(wins == 1);
        struct cpu *cpu = th.cpu;
        if (cpu != cpus)
            assert(dispatch_ready(cpu, i) == OK);
        assert(th.state == RUNNING && cpu->current == &th);
        uint64_t token;
        assert(sched_save(cpu, PREEMPT, i + 1, false, &token) == OK);
        assert(sched_saved(cpu, token - 1) == CLOSED && cpu->current == &th);
        assert(sched_saved(cpu, token) == OK && sched_saved(cpu, token) == CLOSED);
        if (cpu != cpus)
            assert(sched_migrate(&th, cpus) == OK);
    }
    for (unsigned i = 0; i < CPUS - 1; ++i)
        assert(!pthread_join(peers[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    assert(dispatch_ready(cpus, ROUNDS) == OK);
    stop(&th);
    release_task(&task);
    check_empty(&owner);
}

static struct sys_runtime runtime;
struct participant {
    struct task task;
    struct thread thread;
    struct address_space space;
    struct fd_entry entries[4];
    struct sys_context call;
    uint32_t index;
};

static int64_t local(struct participant *p, uint64_t group, uint64_t op, int fd,
                     uint64_t va, uint64_t bytes)
{
    struct pacha_regs r = {group, op, fd, va, bytes, 0, 0};
    int64_t result = sys_parallel(&p->call, &r);
    assert(!lock_current()->top);
    return result;
}

static void *allocate(void *arg)
{
    struct participant *p = arg;
    parallel_enter(&graph, p->index);
    /* 全員が同時に参加できることを先に確かめる。この時点では編集者はいない。 */
    synchronize();
    assert(!sys_private_fault(&runtime, &p->task, BASE - P, VM_WRITE));
    assert(sys_private_fault(&runtime, &p->task, BASE, VM_WRITE));
    struct pacha_alloc *args = (void *)access_page(&p->space, BASE, VM_WRITE);
    *args = (struct pacha_alloc){{-1, 0, R_DUP | R_SEND}, 1};
    struct pacha_dup *dup = (void *)((char *)args + 64);
    *dup = (struct pacha_dup){1, 0, R_SEND};
    parallel_leave(&graph, p->index);
    for (unsigned i = 0; i < ROUNDS; ++i) {
        parallel_enter(&graph, p->index);
        assert(local(p, PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1, BASE, sizeof *args) == 0);
        assert(local(p, PACHA_SYS_FD, PACHA_FD_DUP, 0, BASE + 64, sizeof *dup) == 1);
        assert(local(p, PACHA_SYS_FD, PACHA_FD_CLOSE, 0, 0, 0) == OK && !p->call.reap);
        assert(local(p, PACHA_SYS_IPC, PACHA_INLINE | PACHA_IPC_SEND, 1, i, 0) == OK);
        assert(local(p, PACHA_SYS_FD, PACHA_FD_CLOSE, 1, 0, 0) == OK && p->call.reap);
        parallel_leave(&graph, p->index);
        edit_begin(&graph);
        sys_collect_deferred(&runtime);
        p->call.reap = false;
        edit_end(&graph);
    }
    return NULL;
}

/* 完了側が起床できるのは退避済みのThreadだけ。元CPUのキューへ戻し、
 * 同じThreadを二度登録した場合はその場で検出する。 */
static void wake(struct thread *th)
{
    struct cpu *cpu = th->cpu;
    struct lock_guard queue;
    guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
    assert(!cpu->current && !cpu->queued && sched_wake(cpu, th) == OK);
    guard_drop(&queue);
}

static void park(struct participant *p, unsigned time)
{
    struct thread *th = &p->thread;
    struct cpu *cpu = &cpus[p->index];
    struct lock_guard thread, queue;
    uint64_t token;
    guard_take(&thread, &th->run_lock, LOCK_THREAD, (uintptr_t)th);
    guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
    int result = sched_save(cpu, PARK, time, true, &token);
    guard_drop(&queue);
    guard_drop(&thread);
    if (result == AGAIN)
        return;
    assert(result == OK);
    guard_take(&thread, &th->run_lock, LOCK_THREAD, (uintptr_t)th);
    guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
    assert(sched_saved(cpu, token) == OK);
    guard_drop(&queue);
    guard_drop(&thread);
}

static void *exchange(void *arg)
{
    struct participant *p = arg;
    struct cpu *cpu = &cpus[p->index];
    bool server = p->index % 2;
    unsigned char *page = access_page(&p->space, BASE, VM_WRITE);
    struct pacha_delivery *out = (void *)(page + 512);
    struct pacha_regs regs = {PACHA_SYS_IPC, server ? PACHA_IPC_RECEIVE : PACHA_IPC_CALL,
        0, BASE, server ? sizeof(struct pacha_receive) : sizeof(struct pacha_call),
        BASE + 512, sizeof *out};
    parallel_enter(&graph, p->index);
    for (unsigned i = 0; i < ROUNDS; ++i) {
        if (!server) {
            struct pacha_call *call = (void *)page;
            *call = (struct pacha_call){.message = {.size = 1, .data = {(uint8_t)i}},
                                        .receive = {16, 0, UINT64_MAX}};
            assert(sys_parallel(&p->call, &regs) == SYS_PENDING);
        }
        synchronize();
        if (server) {
            *(struct pacha_receive *)page = (struct pacha_receive){16, 0, 0};
            assert(sys_parallel(&p->call, &regs) == OK);
            assert(out->message.size == 1 && out->message.data[0] == (uint8_t)i);
        }
        /* 配送後に返信とPARKを同時に開始する。どちらが先でも返信を一度だけ
         * 回収でき、次の周回で同じ返信枠と出力ページを再利用できる。 */
        synchronize();
        if (server)
            assert(local(p, PACHA_SYS_IPC, PACHA_IPC_REPLY | PACHA_INLINE, out->reply, i, 0) == OK);
        else
            park(p, i + 1);
        synchronize();
        if (!server) {
            if (p->thread.state == READY)
                assert(dispatch_ready(cpu, i + 1) == OK);
            assert(cpu->current == &p->thread && !cpu->head && !cpu->queued);
            assert(sys_parallel(&p->call, NULL) == OK && !p->call.pending);
            assert(out->flags == PACHA_DELIVERED && out->message.size == 16);
            assert(out->message.data[0] == (uint8_t)i && out->message.data[1] == i >> 8);
        }
    }
    parallel_leave(&graph, p->index);
    return NULL;
}

static void messages(struct participant *p)
{
    pthread_t peers[CPUS];
    for (unsigned i = 0; i < CPUS; i += 2) {
        p[i].thread.notify = wake;
        struct pacha_alloc *args = (void *)access_page(&p[i].space, BASE, VM_WRITE);
        *args = (struct pacha_alloc){{-1, 0, R_CALL | R_RECV | R_TRANSFER}, 1};
        assert(local(&p[i], PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1, BASE, sizeof *args) == 0);
        struct capability cap;
        assert(fd_transfer(&p[i].task.files, 0, R_RECV, &cap) == OK);
        assert(fd_install(&p[i + 1].task.files, 0, &cap, 0) == OK);
    }
    for (unsigned i = 0; i < CPUS; ++i)
        assert(!pthread_create(&peers[i], NULL, exchange, &p[i]));
    for (unsigned i = 0; i < CPUS; ++i)
        assert(!pthread_join(peers[i], NULL));
    for (unsigned i = 0; i < CPUS; ++i) {
        p[i].thread.notify = NULL;
        assert(local(&p[i], PACHA_SYS_FD, PACHA_FD_CLOSE, 0, 0, 0) == OK);
    }
    sys_collect_deferred(&runtime);
    assert(!runtime.live && !runtime.candidates);
}

/* 独立した4個のFD表から同じEventに加算する。集計値は全員の終了後に
 * 一度だけ読み出し、加算の消失と重複の両方を検出する。 */
static void *increment(void *arg)
{
    struct participant *p = arg;
    parallel_enter(&graph, p->index);
    synchronize();
    for (unsigned i = 0; i < ROUNDS; ++i)
        assert(local(p, PACHA_SYS_IO, PACHA_IO_WRITE, 0, BASE, sizeof(struct pacha_list)) == 8);
    parallel_leave(&graph, p->index);
    return NULL;
}

static void shared_event(struct participant *p)
{
    pthread_t peers[CPUS];
    struct pacha_event_create *a = (void *)access_page(&p->space, BASE, VM_WRITE);
    *a = (struct pacha_event_create){.create = {-1, 0, R_READ | R_WRITE | R_TRANSFER}};
    assert(local(p, PACHA_SYS_IO, PACHA_IO_EVENT, -1, BASE, sizeof *a) == 0);
    for (unsigned i = 0; i < CPUS; ++i) {
        if (i) {
            struct capability cap;
            assert(fd_transfer(&p->task.files, 0, R_WRITE, &cap) == OK);
            assert(fd_install(&p[i].task.files, 0, &cap, 0) == OK);
        }
        unsigned char *data = access_page(&p[i].space, BASE, VM_WRITE);
        *(struct pacha_list *)(void *)data = (struct pacha_list){BASE + 64, 1};
        *(struct pacha_range *)(void *)(data + 64) = (struct pacha_range){BASE + 128, 8};
        *(uint64_t *)(void *)(data + 128) = 1;
    }
    for (unsigned i = 0; i < CPUS; ++i)
        assert(!pthread_create(&peers[i], NULL, increment, &p[i]));
    for (unsigned i = 0; i < CPUS; ++i)
        assert(!pthread_join(peers[i], NULL));
    assert(local(p, PACHA_SYS_IO, PACHA_IO_READ, 0, BASE, sizeof(struct pacha_list)) == 8);
    uint64_t total;
    assert(user_read(&p->space, BASE + 128, &total, 8) == OK && total == CPUS * ROUNDS);
    for (unsigned i = 0; i < CPUS; ++i)
        assert(local(&p[i], PACHA_SYS_FD, PACHA_FD_CLOSE, 0, 0, 0) == OK);
    sys_collect_deferred(&runtime);
    assert(!runtime.live && !runtime.candidates);
}

static void resources(void)
{
    struct participant p[CPUS] = {0};
    pthread_t peers[CPUS];
    sched_init(&scheduler, cpus, CPUS);
    assert(sys_init(&runtime, &pool, &scheduler) == OK);
    assert(!pthread_barrier_init(&barrier, NULL, CPUS));
    struct vm_region region = {.address = BASE, .length = P, .private = true,
                               .protection = RW, .ceiling = RW};
    for (unsigned i = 0; i < CPUS; ++i) {
        uint64_t va;
        assert(task_create(&p[i].task, &owner) == OK);
        assert(space_create(&p[i].space, &pool, &owner, NULL, 0, NULL) == OK);
        assert(task_attach_space(&p[i].task, &p[i].space) == OK);
        assert(space_map(&p[i].space, &region, 1, &va) == OK);
        assert(fd_grow(&p[i].task.files, &owner, p[i].entries, 4) == OK);
        start(&p[i].thread, &p[i].task, &cpus[i]);
        assert(dispatch_ready(&cpus[i], 0) == OK);
        p[i].call = (struct sys_context){.runtime = &runtime, .thread = &p[i].thread};
        p[i].index = i;
    }
    /* 初期化後は4個の独立したFD表が同じFactoryと物理メモリを使う。 */
    graph.next = graph.owner = UINT32_MAX - 3;
    for (unsigned i = 0; i < CPUS; ++i)
        assert(!pthread_create(&peers[i], NULL, allocate, &p[i]));
    for (unsigned i = 0; i < CPUS; ++i)
        assert(!pthread_join(peers[i], NULL));
    assert(!runtime.live && graph.next == graph.owner && !graph.editing);
    assert(runtime.next_id == CPUS * ROUNDS);
    messages(p);
    shared_event(p);
    for (unsigned i = 0; i < CPUS; ++i) {
        assert(!members[i].active);
        stop(&p[i].thread);
        release_task(&p[i].task);
    }
    assert(!pthread_barrier_destroy(&barrier));
}

void test_parallel(void)
{
    vm_setup();
    edit_begin(&graph);
    assert(!parallel_try_enter(&graph, 0) && !members[0].active);
    edit_end(&graph);
    assert(parallel_try_enter(&graph, 0));
    parallel_leave(&graph, 0);
    ownership();
    resources();
    vm_teardown();
    puts("Phase 7 passed 500 dispatch/migration races, 2000 FD lifecycles and 1000 reply/park races");
}
