#include "memory_test.h"
#include "ipc.h"
#include "io.h"
#include "futex.h"
#include <pthread.h>
#include <string.h>

static struct task task;
static struct thread threads[3];
static struct cpu cpus[3];
static struct scheduler scheduler;
static struct fd_table *const files = &task.files;
static const struct ipc_capacity full = { IPC_BYTES, IPC_FDS };

static void take(struct thread *th, int expected)
{
    int result;
    assert(wait_take(th, th->wait.token, &result) == OK && result == expected);
}

static struct object *drop(struct fd_table *t, uint32_t number)
{
    struct capability cap;
    assert(fd_close(t, number, &cap) == OK);
    return cap_drop(&cap);
}

static void close_port(uint32_t number)
{
    struct io_port *p = (struct io_port *)drop(files, number);
    assert(p && io_close(p) == OK);
}

static void messages(void)
{
    struct thread *th = threads;
    uint32_t ids[2], event;
    /* 片側分しか買えない場合も、先に確保したページと両方の予約番号を返す。 */
    struct factory small;
    factory_root(&small, (struct budget){PAGE_SIZE, 0});
    assert(ipc_open(&ram, &small, files, 1, true, ids) == QUOTA);
    check_empty(&small);
    assert(!files->slots[0].flags && !files->slots[1].flags);
    assert(!files->slots[0].generation && !files->slots[1].generation);
    assert(ipc_open(&ram, &owner, files, 1, true, ids) == OK);
    struct endpoint *a = (struct endpoint *)files->slots[ids[0]].cap.object;
    struct endpoint *b = (struct endpoint *)files->slots[ids[1]].cap.object;
    assert(io_event(&ram, &owner, files, 7, PACHA_EVENT_DRAIN, &event) == OK);
    struct io_port *p = (struct io_port *)files->slots[event].cap.object;
    struct fd_entry entries[5];
    struct fd_table server = {0};
    assert(fd_grow(&server, &owner, entries, 5) == OK);

    struct ipc_message m = ipc_words(42, 84);
    m.count = 2;
    m.fd[0] = m.fd[1] = event;
    m.rights[0] = R_READ;
    m.rights[1] = R_EXEC;
    assert(ipc_send(a, files, &m) == DENIED && p->object.refs == 1);
    m.count = 1;
    struct ipc_result reply, received;
    struct ipc_message oversized = { .size = IPC_BYTES + 1 };
    assert(ipc_send(a, files, &oversized) == LIMIT);
    oversized = (struct ipc_message){ .count = IPC_FDS + 1 };
    assert(ipc_send(a, files, &oversized) == LIMIT && !b->head);
    assert(ipc_call(a, th, &m, full, &reply, 10, 10) == TIMEOUT);
    assert(!reply.flags && p->object.refs == 1);
    assert(ipc_call(a, th, &m, full, &reply, 20, 10) == OK);
    uint32_t number;
    assert(fd_find(files, 0, &number) == OK && number == 7);
    struct capability old;
    assert(fd_replace(files, event, 3, R_READ, 0, &old) == BUSY);
    assert(wait_expire(th, th->wait.token, 20) == OK);
    assert(!reply.flags && !b->head && ipc_discard(th, &old) && !cap_drop(&old));
    assert(!ipc_discard(th, &old) && p->object.refs == 1);
    take(th, TIMEOUT);

    assert(ipc_call(a, th, &m, (struct ipc_capacity){16, 1}, &reply, 40, 20) == OK);
    assert(ipc_send(a, files, &m) == OK);
    assert(ipc_send(a, files, &m) == AGAIN);
    m.data[0] = 99;
    assert(ipc_receive(b, &server, (struct ipc_capacity){15, 1}, &received, NULL) == LIMIT);
    uint32_t held[4];
    assert(fd_reserve(&server, held, 4) == OK);
    assert(ipc_receive(b, &server, full, &received, NULL) == LIMIT && !reply.flags);
    assert(!entries[4].flags && !entries[4].generation);
    fd_unreserve(&server, held, 4);
    assert(ipc_receive(b, &server, full, &received, NULL) == OK);
    assert(reply.flags == IPC_DELIVERED && received.message.data[0] == 42);
    assert(received.message.data[8] == 84 && received.message.fd[0] == 0);
    struct object *obj;
    assert(fd_acquire(&server, 0, OBJ_EVENT, R_WRITE, &obj) == DENIED);
    assert(fd_acquire(&server, 0, OBJ_EVENT, R_READ, &obj) == OK && !object_put(obj));
    uint32_t ticket = received.reply_fd;
    assert(fd_dup(&server, ticket, 0, 0, 0, &number) == DENIED);
    assert(fd_transfer(&server, ticket, 0, &old) == DENIED);
    assert(ipc_reply(&server, ticket, &(struct ipc_message){.size = 17}) == LIMIT);
    assert(ipc_reply(&server, ticket, &m) == BAD_FD);
    assert(wait_expire(th, th->wait.token, 40) == OK);
    take(th, TIMEOUT);
    assert(reply.flags == IPC_DELIVERED && !drop(&server, 0));
    assert(ipc_receive(b, &server, full, &received, NULL) == OK && received.reply_fd == -1);
    assert(!drop(&server, received.message.fd[0]));

    /* 旧返信FDを保持したまま同じThreadが再びcallしても、旧権限は復活しない。 */
    assert(ipc_call(a, th, &m, full, &reply, 80, 50) == OK);
    assert(ipc_reply(&server, ticket, &m) == CLOSED && th->wait.state == ARMED);
    assert(ipc_receive(b, &server, full, &received, NULL) == LIMIT);
    assert(!drop(&server, ticket));
    assert(ipc_receive(b, &server, full, &received, NULL) == OK);
    ticket = received.reply_fd;
    assert(!drop(&server, ticket));
    take(th, CLOSED);
    assert(!drop(&server, 0));

    m.rights[0] = R_READ | R_TRANSFER;
    assert(ipc_call(a, th, &m, full, &reply, 90, 60) == OK);
    uint64_t save;
    assert(sched_save(cpus, PARK, 60, false, &save) == OK);
    assert(sched_saved(cpus, save) == OK && th->state == BLOCKED);
    assert(ipc_receive(b, &server, full, &received, NULL) == OK);
    ticket = received.reply_fd;
    m.fd[0] = received.message.fd[0];
    m.rights[0] = R_READ;
    assert(ipc_reply_receive(b, &server, ticket, &m, full, &received, NULL) == AGAIN);
    assert(received.flags == IPC_REPLIED && reply.flags == IPC_DELIVERED);
    assert(ipc_reply(&server, ticket, &m) == BAD_FD);
    assert(wait_expire(th, th->wait.token, 90) == CLOSED);
    assert(source_ready(&b->source) == th && !source_ready(&b->source));
    assert(sched_wake(cpus, th) == OK && sched_dispatch(cpus, 70) == OK);
    take(th, OK);
    assert(reply.message.fd[0] == 3 && files->slots[3].cap.rights == R_READ);
    assert(!drop(files, 3) && !drop(&server, 0));
    assert(fd_find(files, 0, &number) == OK && number == 3);

    uint64_t bits;
    struct ipc_wait wait = {th, 100, 70};
    assert(ipc_take(b, 4, &bits, &wait) == IPC_WAITING);
    assert(sched_save(cpus, PARK, 71, false, &save) == OK);
    assert(ipc_notify(a, 2) == OK && th->wait.state == ARMED);
    assert(ipc_notify(a, 6) == OK && !source_ready(&b->source));
    assert(sched_saved(cpus, save) == OK && sched_dispatch(cpus, 72) == OK);
    take(th, OK);
    wait.now = 72;
    assert(ipc_take(b, 4, &bits, &wait) == OK && bits == 4);
    assert(ipc_take(b, 4, &bits, NULL) == AGAIN);
    assert(ipc_take(b, 7, &bits, NULL) == OK && bits == 2);
    assert(ipc_receive(b, files, full, &received, &wait) == IPC_WAITING);
    m.fd[0] = event;
    assert(ipc_send(a, files, &m) == OK);
    take(th, OK);
    assert(ipc_call(a, th, &m, full, &reply, 100, 72) == OK);
    ipc_shutdown(b);
    take(th, CLOSED);
    assert(ipc_discard(th, &old) && !cap_drop(&old));
    assert(ipc_send(a, files, &m) == CLOSED);
    assert(ipc_drain(b, &old) && !cap_drop(&old) && !ipc_drain(b, &old));
    assert(ipc_notify(b, 1) == CLOSED);
    assert(ipc_reap(&ram, a) == BUSY);
    assert(drop(files, ids[0]) && drop(files, ids[1]));
    assert(ipc_reap(&ram, a) == OK);
    close_port(event);
    assert(io_reap(&ram, p->stream) == OK);
    struct factory *last;
    assert(fd_destroy(&server, &last) == OK && !last);
}

static void streams(void)
{
    uint32_t ids[2];
    assert(io_pipe(&ram, &owner, files, 4, ids) == OK);
    struct io_port *r = (struct io_port *)files->slots[ids[0]].cap.object;
    struct io_port *w = (struct io_port *)files->slots[ids[1]].cap.object;
    unsigned char src[] = "abcdef", dst[8] = {0};
    struct io_vec in[] = {{src, 2}, {src + 2, 4}}, out = {dst, 2};
    size_t n;
    assert(io_transfer(r, false, &out, 1, &n) == AGAIN);
    assert(io_wait(r, threads, false, 100, 75) == OK);
    assert(io_transfer(w, true, in, 2, &n) == OK && n == 4);
    take(threads, OK);
    assert(io_transfer(w, true, in, 2, &n) == AGAIN && !n);
    assert(io_transfer(r, false, &out, 1, &n) == OK && n == 2);
    assert(io_transfer(w, true, in, 1, &n) == OK && n == 2);
    close_port(ids[1]);
    out.size = 8;
    assert(io_transfer(r, false, &out, 1, &n) == OK && n == 4 && !memcmp(dst, "cdab", 4));
    assert(io_transfer(r, false, &out, 1, &n) == OK && n == 0);
    close_port(ids[0]);
    assert(io_reap(&ram, r->stream) == OK);

    uint32_t fd;
    assert(io_event(&ram, &owner, files, UINT64_MAX, PACHA_EVENT_DRAIN, &fd) == INVALID);
    assert(io_event(&ram, &owner, files, 1, PACHA_EVENT_DRAIN, &fd) == OK);
    r = (struct io_port *)files->slots[fd].cap.object;
    uint64_t value = UINT64_MAX - 1;
    unsigned char *p = (unsigned char *)&value;
    struct io_vec split[] = {{p, 3}, {p + 3, 5}};
    assert(io_transfer(r, true, split, 2, &n) == AGAIN);
    value = UINT64_MAX;
    assert(io_transfer(r, true, split, 2, &n) == INVALID);
    value = 9;
    assert(io_transfer(r, true, split, 2, &n) == OK);
    assert(io_transfer(r, false, split, 1, &n) == INVALID);
    assert(io_transfer(r, false, split, 2, &n) == OK && value == 10);
    close_port(fd);
    assert(io_reap(&ram, r->stream) == OK);

    assert(io_event(&ram, &owner, files, 2, 99, &fd) == INVALID);
    assert(io_event(&ram, &owner, files, 2, PACHA_EVENT_SEMAPHORE, &fd) == OK);
    r = (struct io_port *)files->slots[fd].cap.object;
    assert(io_transfer(r, false, split, 1, &n) == INVALID);
    assert(io_transfer(r, false, split, 2, &n) == OK && n == 8 && value == 1);
    assert(io_transfer(r, false, split, 2, &n) == OK && n == 8 && value == 1);
    assert(io_transfer(r, false, split, 2, &n) == AGAIN && n == 0);
    close_port(fd);
    assert(io_reap(&ram, r->stream) == OK);

    struct timer_queue q = {0};
    struct timer_setting old, set = {100, 10};
    assert(io_timer(&ram, &owner, files, &q, &fd) == OK);
    r = (struct io_port *)files->slots[fd].cap.object;
    assert(io_arm(r, &set, &old) == OK && !old.first);
    assert(io_wait(r, threads, false, 200, 75) == OK);
    assert(sched_deadline(cpus, &q) == 100 && !io_expire(&q, 99));
    assert(io_expire(&q, 139) == r->stream);
    take(threads, OK);
    assert(io_transfer(r, false, split, 2, &n) == OK && value == 4);
    assert(sched_deadline(cpus, &q) == 140);
    set = (struct timer_setting){UINT64_MAX - 1, 2};
    assert(io_arm(r, &set, &old) == OK && old.first == 140);
    assert(io_expire(&q, UINT64_MAX) && !q.timers);
    assert(io_arm(r, NULL, &old) == OK && !old.first);
    r->stream->epoch_ns = 100;
    assert(io_arm(r, &set, &old) == LIMIT && !q.timers);
    set = (struct timer_setting){UINT64_MAX - 101, 2};
    assert(io_arm(r, &set, &old) == OK);
    assert(io_expire(&q, set.first) == r->stream && !q.timers);
    assert(io_arm(r, NULL, &old) == OK && !old.first);
    close_port(fd);
    assert(io_reap(&ram, r->stream) == OK);
}

static void depth_limit(struct address_space *s, uint64_t addr)
{
    /* 先に末端側からつなぐ。32所有者までは成功し、次の要求は登録前に失敗する。 */
    enum { KEYS = 33 };
    struct futex_domain d = {0};
    struct futex f[KEYS] = {0};
    struct thread th[KEYS + 1] = {0};
    for (unsigned i = 0; i <= KEYS; ++i) {
        th[i].state = RUNNING;
        th[i].base_weight = th[i].weight = 100 + i;
        if (i < KEYS) {
            assert(futex_bind(&d, &f[i], s, addr + i * 4) == OK);
            assert(futex_pi_lock(&f[i], &th[i], i + 1, 200, 100) == OK);
        }
        if (i) {
            int error = futex_pi_lock(&f[i - 1], &th[i], i + 1, 200, 100);
            assert(error == (i == KEYS ? LIMIT : OK));
        }
    }
    assert(th[KEYS].wait.state == IDLE && th[0].weight == 132);
    for (unsigned i = KEYS; i > 1; --i) {
        struct thread *waiter = &th[i - 1];
        assert(wait_complete(waiter, waiter->wait.token, CANCELLED) == OK);
        take(waiter, CANCELLED);
        assert(th[0].weight == 100 + i - 2);
    }
    for (unsigned i = 0; i < KEYS; ++i) {
        assert(futex_pi_unlock(&f[i], &th[i]) == OK);
        assert(futex_unbind(&f[i]) == OK);
    }
    assert(!d.source.attached && !d.keys);
}

static void futexes(void)
{
    struct address_space s;
    assert(space_create(&s, &pool, &owner, NULL, 0, NULL) == OK);
    struct vm_region v = { .address = BASE, .length = P, .private = true,
                           .protection = RW, .ceiling = RW };
    uint64_t addr;
    assert(space_map(&s, &v, 1, &addr) == OK);
    uint32_t *words = (uint32_t *)access_page(&s, addr, VM_WRITE);
    struct futex_domain d = {0};
    struct futex a = {0}, b = {0}, duplicate = {0};
    assert(futex_bind(&d, &a, &s, addr + 1) == INVALID);
    assert(futex_bind(&d, &a, &s, addr) == OK);
    assert(futex_bind(&d, &duplicate, &s, addr) == BUSY);
    assert(futex_bind(&d, &b, &s, addr + 4) == OK);
    assert(space_unmap(&s, addr, P) == BUSY);
    struct thread *x = threads, *y = threads + 1, *z = threads + 2;
    uint32_t n;
    assert(futex_wait(&a, x, 1, 200, 100) == AGAIN && !a.waiters.first);
    assert(futex_wait(&a, x, 0, 200, 100) == OK);
    assert(futex_wait(&a, y, 0, 200, 100) == OK);
    assert(futex_unbind(&a) == BUSY);
    assert(futex_requeue(&a, &a, 0, 1, 1, &n) == INVALID);
    assert(futex_requeue(&a, &b, 1, 1, 1, &n) == AGAIN && !n);
    assert(futex_requeue(&a, &b, 0, 1, 1, &n) == OK && n == 2);
    assert(!a.waiters.first && b.waiters.first == y && y->waiting_on == &b);
    take(x, OK);
    assert(futex_exchange(&b, &a, 1, &n, x, 0, 100, 100) == TIMEOUT && n == 1);
    take(y, OK);
    assert(futex_exchange(&b, &a, 1, &n, x, 0, 200, 100) == OK && !n);
    assert(futex_update(&a, 1, 2, 1, &n) == AGAIN && !n);
    assert(futex_update(&a, 0, 2, 1, &n) == OK && n == 1 && words[0] == 2);
    take(x, OK);
    assert(futex_update(&a, 2, 0, 1, &n) == OK && !n);

    assert(sched_weight(x, 100, 100, false) == OK);
    assert(sched_weight(y, 200, 100, false) == OK);
    assert(sched_weight(z, 500, 100, false) == OK);
    assert(futex_pi_lock(&a, x, 1, 200, 100) == OK);
    assert(futex_pi_lock(&b, y, 2, 200, 100) == OK);
    assert(futex_pi_lock(&a, y, 2, 200, 100) == OK && x->weight == 200);
    assert(futex_pi_lock(&b, x, 1, 200, 100) == BUSY);
    assert(futex_pi_lock(&b, z, 3, 120, 100) == OK);
    assert(x->weight == 500 && y->weight == 500);
    assert(futex_wake(&b, 1, &n) == BUSY && !n);
    assert(sched_weight(z, 800, 100, true) == OK && x->weight == 800);
    assert(wait_expire(z, z->wait.token, 120) == OK);
    take(z, TIMEOUT);
    assert(x->weight == 200 && y->weight == 200);
    assert(futex_pi_unlock(&a, z) == DENIED);
    words[0] = 99;
    assert(futex_pi_unlock(&a, x) == AGAIN && a.owner == x);
    words[0] = 1;
    assert(futex_pi_unlock(&a, x) == OK && x->weight == 100 && words[0] == 2);
    take(y, OK);
    assert(futex_pi_lock(&b, z, 3, 200, 120) == OK);
    assert(thread_exit(y, 0) == OK && !words[0] && !words[1]);
    take(z, CLOSED);
    assert(!d.source.attached);
    assert(futex_unbind(&a) == OK && futex_unbind(&b) == OK && !d.keys);
    depth_limit(&s, addr);
    assert(space_destroy(&s) == OK);
}

static struct klock shared_lock;
static unsigned total;

static void *contend(void *unused)
{
    (void)unused;
    struct lock_context ctx = {0};
    struct lock_guard guard;
    for (unsigned i = 0; i < 10000; ++i) {
        assert(lock_enter(&ctx, &guard, &shared_lock, LOCK_FD, 1) == OK);
        ++total;
        assert(lock_leave(&ctx, &guard) == OK);
    }
    return NULL;
}

static void locks(void)
{
    struct lock_context ctx = {0}, irq = { .interrupt = true };
    struct klock a = {0}, b = {0};
    struct lock_guard first, second;
    assert(lock_enter(&ctx, &first, &a, LOCK_FD, 2) == OK);
    assert(lock_enter(&irq, &second, &a, LOCK_FD, 2) == AGAIN);
    assert(lock_enter(&ctx, &second, &a, LOCK_CPU, 3) == DENIED);
    assert(lock_enter(&ctx, &second, &b, LOCK_FACTORY, 3) == DENIED);
    assert(lock_enter(&ctx, &second, &b, LOCK_FD, 1) == DENIED);
    assert(lock_enter(&ctx, &second, &b, LOCK_FD, 3) == OK);
    assert(lock_leave(&ctx, &first) == DENIED);
    assert(lock_leave(&ctx, &second) == OK && lock_leave(&ctx, &first) == OK);
    pthread_t workers[4];
    for (unsigned i = 0; i < 4; ++i)
        assert(!pthread_create(&workers[i], NULL, contend, NULL));
    for (unsigned i = 0; i < 4; ++i)
        assert(!pthread_join(workers[i], NULL));
    assert(total == 40000);
}

static struct lock_context *host_context(void)
{
    static _Thread_local struct lock_context context;
    return &context;
}

void test_channels(void)
{
    assert(lock_init(NULL) == INVALID);
    assert(lock_init(host_context) == OK);
    assert(lock_init(host_context) == BUSY);
    vm_setup();
    struct fd_entry table[16];
    assert(task_create(&task, &owner) == OK);
    assert(fd_grow(files, &owner, table, 16) == OK);
    sched_init(&scheduler, cpus, 3);
    for (unsigned i = 0; i < 3; ++i) {
        struct thread *th = &threads[i];
        assert(thread_create(th, &task, &owner, ALL_CPUS) == OK);
        assert(thread_add_start(th) == OK);
        assert(thread_start(&cpus[i], th) == OK);
        thread_drop_start(th);
        assert(sched_dispatch(&cpus[i], 0) == OK);
    }
    messages();
    test_channel_races(threads);
    streams();
    futexes();
    locks();
    assert(task_exit(&task, 0) == OK);
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t id;
        assert(sched_save(&cpus[i], EXIT_THREAD, 210, true, &id) == OK);
        assert(sched_saved(&cpus[i], id) == OK);
        release_thread(&threads[i]);
    }
    release_task(&task);
    vm_teardown();
    puts("Phase 3 IPC, IO, futex and lock tests passed");
}
