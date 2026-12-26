#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include "memory_test.h"
#include "api.h"
#include "job.h"
#include <string.h>

/* テスト用の番地も全て通常のページ表を通す。ホストのポインタはABIに渡さない。 */
#define IN (BASE + P - 8)
#define OUT (BASE + 3 * P - 8)
#define EXTRA (BASE + 4 * P)
#define END (BASE + 6 * P)
static struct address_space space;
static struct task caller;
static struct thread th[2];
static struct sys_runtime runtime;
static struct sys_context first, second;

static void put(uint64_t va, const void *src, size_t size)
{
    struct user_span pin = {0};
    assert(user_pin(&space, va, size, true, &pin) == OK);
    user_write(&pin, src, size);
    user_unpin(&pin);
}

static int64_t run(struct sys_context *c, uint64_t group, uint64_t op, int fd,
                   const void *input, size_t length, void *output, size_t capacity)
{
    struct pacha_regs regs = {group, op, fd, length ? IN : 0, length, capacity ? OUT : 0, capacity};
    if (length)
        put(IN, input, length);
    int64_t result = pacha_syscall(c, &regs);
    if (output && result != SYS_PENDING)
        assert(user_read(&space, OUT, output, capacity) == OK);
    return result;
}

static void close_fd(int fd)
{
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0) == OK);
}

static void malformed(void)
{
    unsigned count = 0;
    for (unsigned group = 1; group <= PACHA_SYS_SYSTEM; ++group) {
        unsigned op = 1;
        for (; sys_spec(group, op); ++op) {
            const struct sys_spec *s = sys_spec(group, op);
            struct pacha_regs regs = {group, op, s->target ? 0 : UINT64_MAX, 0, UINT64_MAX, 0, 0};
            int64_t result = pacha_syscall(&first, &regs);
            assert(result == INVALID);
            regs.r10 = s->input;
            regs.rdx = s->input ? IN : 0;
            regs.rsi = s->target ? UINT64_MAX : 0;
            assert(pacha_syscall(&first, &regs) == INVALID);
            assert(!first.pending && !first.target && !first.output.count);
            ++count;
        }
        assert(!sys_spec(group, 0) && !sys_spec(group, op));
    }
    assert(count == 103 && !sys_spec(UINT64_MAX, 1) && !sys_spec(1, UINT64_MAX));
    struct pacha_regs r = {PACHA_SYS_FD, PACHA_FD_INSPECT, UINT64_C(1) << 32, 0, 0, OUT, 16};
    assert(pacha_syscall(&first, &r) == INVALID);
    r.rsi = 0;
    r.rdi |= PACHA_INLINE;
    assert(pacha_syscall(&first, &r) == INVALID);
    r.rdi = PACHA_FD_INSPECT;
    r.r8 = UINT64_MAX - 7;
    assert(pacha_syscall(&first, &r) == FAULT);
    r.r8 = OUT;
    r.r9 = 15;
    assert(pacha_syscall(&first, &r) == LIMIT);
    r.r9 = UINT64_MAX;
    assert(pacha_syscall(&first, &r) == FAULT);
    r = (struct pacha_regs){PACHA_SYS_IO, PACHA_IO_PIPE, UINT64_MAX, IN, sizeof(struct pacha_pair_create), END, 8};
    struct pacha_pair_create pipe = {{{-1, 0, R_READ}, 128}, R_WRITE};
    put(IN, &pipe, sizeof pipe);
    uint64_t used = owner.used.bytes;
    assert(pacha_syscall(&first, &r) == FAULT && owner.used.bytes == used);
    r.rdx = END - 8;
    r.r8 = OUT;
    assert(pacha_syscall(&first, &r) == FAULT);
    struct user_span span = {0};
    assert(user_pin(&space, END - 8, 16, true, &span) == FAULT && !span.count);
    assert(space_protect(&space, END - P, P, VM_READ) == OK);
    assert(user_pin(&space, END - 8, 8, true, &span) == FAULT && !span.count);
    assert(space_protect(&space, END - P, P, RW) == OK);
    struct pacha_list bad = {EXTRA, UINT64_MAX};
    uint64_t address;
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &bad, sizeof bad,
               &address, 8) == LIMIT);
    assert(run(&first, PACHA_SYS_TIME, PACHA_TIME_PAGE, -1, NULL, 0, NULL, 0) == IO);
}

static int64_t platform_test(struct sys_context *c)
{
    assert(c->regs.rax == PACHA_SYS_SYSTEM && c->regs.rdi == PACHA_SYSTEM_LOG_READ);
    assert(c->output.size == 512 && c->vector_count && c->vectors[0].size >= 3);
    memcpy(c->vectors[0].data, "abc", 3);
    return 3;
}

static void platform_boundary(void)
{
    struct object device, log;
    struct capability cap;
    object_init(&device, OBJ_DEVICE, &owner);
    object_init(&log, OBJ_LOG, &owner);
    assert(cap_create(&device, R_CONFIG, &cap) == OK && fd_install(&caller.files, 2, &cap, 0) == OK);
    assert(cap_create(&log, R_READ, &cap) == OK && fd_install(&caller.files, 3, &cap, 0) == OK);
    struct pacha_access access = {.width = 3};
    uint64_t value;
    assert(run(&first, PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, 2, &access, sizeof access,
               &value, 8) == INVALID);
    access.width = 4;
    assert(run(&first, PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, 2, &access, sizeof access,
               &value, 8) == IO);
    assert(run(&first, PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, 3, &access, sizeof access,
               &value, 8) == BAD_FD);
    assert(run(&first, PACHA_SYS_DEVICE, PACHA_DEVICE_ENABLE, 2, &value, 8, NULL, 0) == DENIED);
    struct pacha_log_read read = {0, 512};
    unsigned char buffer[512];
    memset(buffer, 0xaa, sizeof buffer);
    put(OUT, buffer, sizeof buffer);
    runtime.platform = platform_test;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_LOG_READ, 3, &read, sizeof read,
               buffer, sizeof buffer) == 3);
    assert(!memcmp(buffer, "abc", 3) && buffer[3] == 0xaa && buffer[511] == 0xaa);
    runtime.platform = NULL;
    close_fd(2);
    close_fd(3);
    assert(object_put(&log) && object_put(&device));
    struct pacha_system_info info;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, -1, NULL, 0, &info, sizeof info) == OK);
    assert(info.cpus == 2 && info.page_bytes == P && info.pages == ram.count);
    struct pacha_system_usage usage;
    uint64_t cpu = 1;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_USAGE, -1, &cpu, 8, &usage, sizeof usage) == OK);
    assert(usage.free_pages == ram.available[0] && usage.kernel_ns == first.now);
    assert(!usage.user_ns && !usage.idle_ns && !usage.irq_ns);
    cpu = UINT64_MAX;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_USAGE, -1, &cpu, 8, &usage, sizeof usage) == INVALID);
    uint64_t clock = PACHA_TASK_CLOCK;
    struct pacha_time time;
    assert(run(&first, PACHA_SYS_TIME, PACHA_TIME_READ, -1, &clock, 8, &time, sizeof time) == OK);
    assert(time.ns == 2 * first.now);
}

static void resources(void)
{
    struct pacha_derive a = {{32768, 2}, R_USE | R_REVOKE | R_INSPECT};
    int f = run(&first, PACHA_SYS_FACTORY, PACHA_FACTORY_DERIVE, 1, &a, sizeof a, NULL, 0);
    assert(f == 2);
    struct pacha_budget_info info;
    assert(run(&first, PACHA_SYS_FACTORY, PACHA_FACTORY_QUERY, f, NULL, 0, &info, sizeof info) == OK);
    assert(info.limit.bytes == 32768 && !info.used.bytes);
    struct pacha_event_create event = {
        .create = {f, 0, R_READ | R_WAIT | R_INSPECT | R_DUP}, .initial = 17,
    };
    event.reserved = 1;
    assert(run(&first, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &event, sizeof event, NULL, 0) == INVALID);
    event.reserved = 0;
    int e = run(&first, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &event, sizeof event, NULL, 0);
    assert(e == 3);
    struct pacha_dup dup = {6, 0, R_WRITE};
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_DUP, e, &dup, sizeof dup, NULL, 0) == DENIED);
    dup.rights = R_INSPECT;
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_DUP, e, &dup, sizeof dup, NULL, 0) == 6);
    struct pacha_fd_info fd;
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_INSPECT, 6, NULL, 0, &fd, sizeof fd) == OK);
    assert(fd.rights == R_INSPECT && fd.type == PACHA_EVENT);
    struct pacha_list list = {EXTRA, 1};
    struct pacha_range vec = {EXTRA + 128, 8};
    put(EXTRA, &vec, sizeof vec);
    assert(run(&first, PACHA_SYS_IO, PACHA_IO_READ, 6, &list, sizeof list, NULL, 0) == DENIED);
    assert(run(&first, PACHA_SYS_IO, PACHA_IO_READ, e, &list, sizeof list, NULL, 0) == 8);
    uint64_t value;
    assert(user_read(&space, vec.address, &value, 8) == OK && value == 17);
    assert(run(&first, PACHA_SYS_FACTORY, PACHA_FACTORY_REVOKE, f, NULL, 0, NULL, 0) == OK);
    assert(run(&first, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &event, sizeof event, NULL, 0) == CLOSED);
    close_fd(6);
    close_fd(e);
    close_fd(f);
    assert(!runtime.live && !owner.first_child);
    uint64_t minimum = 40;
    struct pacha_table_info table;
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_TABLE, -1, &minimum, 8, &table, sizeof table) == OK);
    assert(table.capacity == minimum && table.free == minimum - 2);
}

static void channels(void)
{
    struct pacha_pair_create a = {{{-1, 0, R_SEND | R_CALL}, 2}, R_RECV | R_WAIT};
    struct pacha_pair pair;
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &a, sizeof a, &pair, sizeof pair) == OK);
    struct pacha_regs send = {PACHA_SYS_IPC, PACHA_IPC_SEND | PACHA_INLINE,
                              pair.first, 11, 22, 0, 0};
    assert(pacha_syscall(&first, &send) == OK);
    struct pacha_receive receive = {64, 4, 0};
    struct pacha_delivery out;
    put(IN, &receive, sizeof receive);
    struct pacha_regs bad = {PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, IN, sizeof receive,
                             END - 8, sizeof out};
    assert(pacha_syscall(&first, &bad) == FAULT);
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, &receive,
               sizeof receive, &out, sizeof out) == OK);
    assert(out.message.size == 16 && out.message.data[0] == 11 && out.message.data[8] == 22);
    struct pacha_call call = {.receive = {64, 1, 120}};
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, &call, sizeof call,
               &out, sizeof out) == SYS_PENDING);
    assert(space_unmap(&space, OUT + 8, P) == BUSY);
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, &receive,
               sizeof receive, &out, sizeof out) == OK && out.reply >= 0);
    struct pacha_reply_receive reply = {.reply = out.reply, .call.receive = {16, 0, 110}};
    reply.call.message.size = 1;
    reply.call.message.data[0] = 77;
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_REPLY_RECEIVE, pair.second, &reply, sizeof reply,
               &out, sizeof out) == SYS_PENDING);
    second.now = 110;
    assert(sys_resume(&second) == TIMEOUT);
    assert(user_read(&space, OUT, &out, sizeof out) == OK && out.flags == PACHA_REPLIED);
    assert(sys_resume(&first) == OK && sys_resume(&first) == CLOSED);
    assert(user_read(&space, OUT, &out, sizeof out) == OK && out.flags == PACHA_DELIVERED);
    assert(out.message.data[0] == 77 && !out.reserved);
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, &call, sizeof call,
               &out, sizeof out) == SYS_PENDING);
    first.now = 120;
    assert(sys_resume(&first) == TIMEOUT && !first.output.count);
    assert(user_read(&space, OUT, &out, sizeof out) == OK && !out.flags);
    call.receive.deadline = 150;
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, &call, sizeof call,
               &out, sizeof out) == SYS_PENDING);
    sys_abort(&first);
    assert(!first.pending && !first.output.count && th->wait.state == IDLE);
    close_fd(pair.first);
    close_fd(pair.second);
    assert(!runtime.live);
}

static void endpoint_watches(void)
{
    struct pacha_pair_create a = {{{-1, 0, R_SEND}, 1}, R_WAIT | R_RECV};
    struct pacha_pair pair;
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &a, sizeof a, &pair, sizeof pair) == OK);
    int other = run(&first, PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1, &a.allocation, sizeof a.allocation, NULL, 0);
    assert(other >= 0);
    struct pacha_watch watch = {pair.second, PACHA_READABLE};
    put(EXTRA, &watch, sizeof watch);
    struct pacha_once once = {{EXTRA, 1}, UINT64_MAX};
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    struct sys_context sender = second;
    struct pacha_regs send = {PACHA_SYS_IPC, PACHA_IPC_SEND | PACHA_INLINE, pair.first, 1, 2, 0, 0};
    /* 監視先の対だけを編集側へ返す。再試行前には配送していない。 */
    assert(sys_parallel(&sender, &send) == SYS_RELOCK);
    assert(sys_resume(&first) == SYS_PENDING);
    send.rsi = other;
    assert(sys_parallel(&sender, &send) == OK);
    /* 両端を閉じ、同じ番号が再利用された後で元の待機を取り消す。 */
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, pair.second, NULL, 0, NULL, 0) == OK);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, pair.first, NULL, 0, NULL, 0) == OK);
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &a, sizeof a, &pair, sizeof pair) == OK);
    assert(pair.second == watch.fd);
    assert(sys_resume(&first) == CANCELLED);
    send.rsi = pair.first;
    assert(sys_parallel(&sender, &send) == OK);
    close_fd(other);
    close_fd(pair.first);
    close_fd(pair.second);
    assert(!runtime.live);
}

static void stream_watches(void)
{
    struct pacha_event_create a = {.create = {-1, 0, R_WRITE | R_READ | R_WAIT}};
    int fd = run(&first, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &a, sizeof a, NULL, 0);
    int other = run(&first, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &a, sizeof a, NULL, 0);
    assert(fd == 2 && other == 3);
    struct pacha_watch watch = {fd, PACHA_READABLE};
    put(EXTRA, &watch, sizeof watch);
    struct pacha_once once = {{EXTRA, 1}, UINT64_MAX};
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);

    struct sys_context sender = second;
    struct pacha_list list = {EXTRA + 64, 1};
    struct pacha_range v = {EXTRA + 128, 8};
    put(IN, &list, sizeof list);
    put(list.address, &v, sizeof v);
    put(v.address, &(uint64_t){7}, 8);
    struct pacha_regs r = {PACHA_SYS_IO, PACHA_IO_WRITE, fd, IN, sizeof list, 0, 0};
    assert(sys_parallel(&sender, &r) == SYS_RELOCK);
    assert(sys_resume(&first) == SYS_PENDING);
    r.rsi = other;
    assert(sys_parallel(&sender, &r) == 8);
    r.rdi = PACHA_IO_READ;
    /* 入れ子の出力先を検査する前にカウンタを消費してはいけない。 */
    put(list.address, &(struct pacha_range){END, 8}, sizeof v);
    assert(sys_parallel(&sender, &r) == SYS_RELOCK);
    put(list.address, &v, sizeof v);
    put(v.address, &(uint64_t){0}, 8);
    assert(sys_parallel(&sender, &r) == 8);
    uint64_t value;
    assert(user_read(&space, v.address, &value, 8) == OK && value == 7);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0) == OK);
    assert(run(&second, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &a, sizeof a, NULL, 0) == fd);
    assert(sys_resume(&first) == CANCELLED);
    close_fd(fd);
    close_fd(other);
    assert(!runtime.live);
}

static int new_set(void)
{
    struct pacha_create create = {-1, 0, R_WAIT | R_CONTROL | R_CANCEL};
    int fd = run(&first, PACHA_SYS_WAIT, PACHA_WAIT_BIND, -1, &create, sizeof create, NULL, 0);
    assert(fd >= 0);
    return fd;
}

static int change_watch(int set, unsigned op, int fd, unsigned flags, uint64_t cookie)
{
    struct pacha_watch_control ctl = {op, fd, op == PACHA_WATCH_DEL ? 0 : PACHA_READABLE, flags, cookie};
    return run(&first, PACHA_SYS_WAIT, PACHA_WAIT_CONTROL, set, &ctl, sizeof ctl, NULL, 0);
}

static int64_t next_batch(struct sys_context *c, int set, uint64_t deadline, struct pacha_event *out)
{
    return run(c, PACHA_SYS_WAIT, PACHA_WAIT_NEXT, set, &deadline, 8, out,
               PACHA_BATCH * sizeof *out);
}

static int new_event(unsigned initial)
{
    struct pacha_event_create a = {
        .create = {-1, 0, R_WRITE | R_READ | R_WAIT | R_DUP}, .initial = initial,
    };
    int fd = run(&first, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &a, sizeof a, NULL, 0);
    assert(fd >= 0);
    return fd;
}

static void transfer_word(int fd, bool write)
{
    struct io_port *port = (struct io_port *)caller.files.slots[fd].cap.object;
    uint64_t value = 1;
    struct io_vec vec = {(unsigned char *)&value, sizeof value};
    size_t bytes;
    assert(io_transfer(port, write, &vec, 1, &bytes) == OK && bytes == sizeof value);
}

static int64_t check_once(int fd, unsigned conditions)
{
    struct pacha_watch watch = {fd, conditions};
    put(EXTRA, &watch, sizeof watch);
    struct pacha_once once = {{EXTRA, 1}, 0};
    return run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0);
}

static void targeted_wakes(void)
{
    int a = new_event(0), b = new_event(0), other = new_event(0);
    struct pacha_watch watches[] = {{a, PACHA_READABLE}, {b, PACHA_READABLE}, {a, PACHA_READABLE}};
    put(EXTRA, watches, sizeof watches);
    struct pacha_once once = {{EXTRA, 3}, UINT64_MAX};
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    transfer_word(other, true);
    assert(!runtime.rechecks);
    transfer_word(a, true);
    assert(runtime.rechecks == &first);
    /* 通知から再検査までに条件が消えた場合、次の成立を取りこぼさない。 */
    transfer_word(a, false);
    sys_recheck_pending(&runtime);
    assert(!runtime.rechecks && first.thread->wait.state == ARMED);
    transfer_word(a, true);
    transfer_word(b, true);
    assert(runtime.rechecks == &first && !first.recheck_next);
    sys_recheck_pending(&runtime);
    assert(first.thread->wait.state == DONE && sys_resume(&first) == 3);
    assert(!caller.files.watch_count && !runtime.rechecks);

    /* 通知を切っている間に状態が戻っても、再登録後の立上りは有効。 */
    transfer_word(a, false);
    transfer_word(b, false);
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    once.watches.count = 1;
    assert(run(&second, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    transfer_word(a, true);
    sys_abort(&first);
    assert(runtime.rechecks == &second && caller.files.watch_count == 1);
    sys_recheck_pending(&runtime);
    assert(second.thread->wait.state == DONE && sys_resume(&second) == 1);
    transfer_word(a, false);

    once.deadline = first.now + 1;
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    transfer_word(a, true);
    assert(wait_expire(first.thread, first.token, once.deadline) == OK);
    sys_recheck_pending(&runtime);
    assert(sys_resume(&first) == TIMEOUT && !caller.files.watch_count);
    transfer_word(a, false);

    once.deadline = UINT64_MAX;
    once.watches.count = 3;
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    transfer_word(b, true);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, a, NULL, 0, NULL, 0) == OK);
    assert(caller.files.watch_count == 1);
    sys_recheck_pending(&runtime);
    assert(sys_resume(&first) == CANCELLED);
    assert(!caller.files.watch_count && !runtime.rechecks);
    close_fd(b);
    close_fd(other);
    assert(!runtime.live);
}

static void peer_closure(void)
{
    struct pacha_event events[PACHA_BATCH];
    struct pacha_pair pair;
    int set = new_set();
    struct pacha_pair_create pipe = {{{-1, 0, R_READ | R_WAIT}, 8}, R_WRITE | R_WAIT};
    assert(run(&first, PACHA_SYS_IO, PACHA_IO_PIPE, -1, &pipe, sizeof pipe, &pair, sizeof pair) == OK);
    struct pacha_watch_control ctl = {
        PACHA_WATCH_ADD, pair.first, PACHA_READABLE | PACHA_PEER_CLOSED, 0, 71
    };
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_CONTROL, set, &ctl, sizeof ctl, NULL, 0) == OK);
    assert(check_once(pair.first, PACHA_PEER_CLOSED) == AGAIN);
    transfer_word(pair.second, true);
    close_fd(pair.second);
    assert(next_batch(&first, set, 0, events) == 1 && events[0].cookie == 71);
    assert(events[0].events == (PACHA_READABLE | PACHA_PEER_CLOSED));
    transfer_word(pair.first, false);
    assert(next_batch(&first, set, 0, events) == 1 && events[0].events == PACHA_PEER_CLOSED);
    assert(check_once(pair.first, PACHA_READABLE) == AGAIN);
    assert(check_once(pair.first, PACHA_PEER_CLOSED) == 1);
    close_fd(pair.first);

    assert(run(&first, PACHA_SYS_IO, PACHA_IO_PIPE, -1, &pipe, sizeof pipe, &pair, sizeof pair) == OK);
    close_fd(pair.first);
    assert(check_once(pair.second, PACHA_WRITABLE) == AGAIN);
    assert(check_once(pair.second, PACHA_PEER_CLOSED) == 1);
    close_fd(pair.second);

    struct pacha_pair_create ipc = {{{-1, 0, R_WAIT | R_RECV}, 1}, R_SEND};
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &ipc, sizeof ipc, &pair, sizeof pair) == OK);
    ctl.fd = pair.first;
    ctl.conditions |= PACHA_WRITABLE;
    ctl.flags = PACHA_EDGE;
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_CONTROL, set, &ctl, sizeof ctl, NULL, 0) == OK);
    assert(next_batch(&first, set, 0, events) == 1 && events[0].events == PACHA_WRITABLE);
    close_fd(pair.second);
    assert(next_batch(&first, set, 0, events) == 1 && events[0].events == PACHA_PEER_CLOSED);
    assert(next_batch(&first, set, 0, events) == AGAIN);
    assert(check_once(pair.first, PACHA_READABLE | PACHA_WRITABLE) == AGAIN);
    assert(check_once(pair.first, PACHA_PEER_CLOSED) == 1);
    close_fd(pair.first);
    int event = new_event(0);
    assert(check_once(event, PACHA_PEER_CLOSED) == INVALID);
    close_fd(event);
    close_fd(set);
    assert(!runtime.live);
}

static void watch_batches(void)
{
    struct pacha_event events[PACHA_BATCH];
    int set = new_set(), fds[33];
    assert(change_watch(set, PACHA_WATCH_ADD, set, 0, 0) == INVALID);
    for (unsigned i = 0; i < 33; ++i) {
        fds[i] = new_event(1);
        assert(change_watch(set, PACHA_WATCH_ADD, fds[i], PACHA_EDGE, i) == OK);
    }
    assert(change_watch(set, PACHA_WATCH_ADD, fds[0], 0, 0) == BUSY);
    for (unsigned start = 0; start < 33; start += PACHA_BATCH) {
        int n = next_batch(&first, set, 0, events);
        assert(n == (start == 32 ? 1 : PACHA_BATCH));
        for (int i = 0; i < n; ++i)
            assert(events[i].cookie == start + i && events[i].events == PACHA_READABLE);
    }
    transfer_word(fds[0], true);
    assert(next_batch(&first, set, 0, events) == AGAIN);
    transfer_word(fds[0], false);
    transfer_word(fds[0], true);
    assert(next_batch(&first, set, 0, events) == 1);
    assert(change_watch(set, PACHA_WATCH_MOD, fds[0], PACHA_ONESHOT, 99) == OK);
    assert(next_batch(&first, set, 0, events) == 1 && events[0].cookie == 99);
    transfer_word(fds[0], false);
    transfer_word(fds[0], true);
    assert(next_batch(&first, set, 0, events) == AGAIN);
    assert(change_watch(set, PACHA_WATCH_MOD, fds[0], 0, 100) == OK);
    for (unsigned i = 0; i < 2; ++i)
        assert(next_batch(&first, set, 0, events) == 1 && events[0].cookie == 100);
    close_fd(fds[0]);
    assert(new_event(1) == fds[0]);
    assert(next_batch(&first, set, 0, events) == AGAIN);
    assert(change_watch(set, PACHA_WATCH_DEL, fds[1], 0, 0) == OK);
    /* replaceが失敗した時だけ元の監視と未取得イベントが残る。 */
    assert(change_watch(set, PACHA_WATCH_ADD, fds[0], 0, 101) == OK);
    struct pacha_dup replace = {fds[0], 0, R_EXEC};
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_REPLACE, fds[1], &replace, sizeof replace, NULL, 0) == DENIED);
    assert(next_batch(&first, set, 0, events) == 1 && events[0].cookie == 101);
    replace.rights = R_WAIT;
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_REPLACE, fds[1], &replace, sizeof replace, NULL, 0) == OK);
    assert(next_batch(&first, set, 0, events) == AGAIN);
    close_fd(set);
    assert(!caller.files.watch_count);
    for (unsigned i = 0; i < 33; ++i) close_fd(fds[i]);
    assert(!runtime.live);
}

static void shared_waits(void)
{
    int a = new_set(), b = new_set(), fd = new_event(0);
    struct pacha_event events[PACHA_BATCH];
    struct factory *f = caller.object.owner;
    uint64_t limit = f->limit.bytes, used = f->used.bytes;
    f->limit.bytes = used;
    assert(change_watch(a, PACHA_WATCH_ADD, fd, 0, 0) == QUOTA);
    f->limit.bytes = limit;
    assert(!caller.files.watch_count && f->used.bytes == used);
    assert(change_watch(a, PACHA_WATCH_ADD, fd, PACHA_EXCLUSIVE, 1) == OK);
    assert(change_watch(b, PACHA_WATCH_ADD, fd, PACHA_EXCLUSIVE, 2) == OK);
    /* 同一の購読では先頭だけが起床する。待機取消は既に確定した通知に触れない。 */
    assert(next_batch(&first, a, 500, events) == SYS_PENDING);
    assert(next_batch(&second, a, 500, events) == SYS_PENDING);
    transfer_word(fd, true);
    assert(first.thread->wait.state == DONE && second.thread->wait.state == ARMED);
    assert(sys_resume(&first) == 1);
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_CANCEL, a, NULL, 0, NULL, 0) == OK);
    assert(sys_resume(&second) == CANCELLED);
    assert(next_batch(&first, b, 0, events) == AGAIN);
    transfer_word(fd, false);
    transfer_word(fd, true);
    assert(next_batch(&first, a, 0, events) == AGAIN);
    assert(next_batch(&first, b, 0, events) == 1 && events[0].cookie == 2);
    /* 選択された登録が消えても、残った登録が現在のレベルを引き継ぐ。 */
    assert(change_watch(b, PACHA_WATCH_DEL, fd, 0, 0) == OK);
    assert(next_batch(&first, a, 0, events) == 1);
    transfer_word(fd, false);
    int normal = new_set();
    assert(change_watch(normal, PACHA_WATCH_ADD, fd, 0, 3) == OK);
    assert(change_watch(b, PACHA_WATCH_ADD, fd, PACHA_EXCLUSIVE, 2) == OK);
    /* 通常通知は排他選択の影響を受けない。待機中の購読を優先する。 */
    assert(next_batch(&second, b, 500, events) == SYS_PENDING);
    transfer_word(fd, true);
    assert(sys_resume(&second) == 1);
    assert(next_batch(&first, normal, 0, events) == 1 && events[0].cookie == 3);
    assert(next_batch(&first, a, 0, events) == AGAIN);
    close_fd(normal);
    assert(change_watch(b, PACHA_WATCH_DEL, fd, 0, 0) == OK);
    assert(change_watch(a, PACHA_WATCH_DEL, fd, 0, 0) == OK);
    assert(f->used.bytes == used);
    assert(next_batch(&second, a, 500, events) == SYS_PENDING);
    close_fd(a);
    assert(sys_resume(&second) == CLOSED);
    close_fd(b);
    close_fd(fd);
    assert(!runtime.live);
}

enum { WATCH_ROUNDS = 300 };
static pthread_barrier_t watch_barrier;

static void sync_watch(void)
{
    int rc = pthread_barrier_wait(&watch_barrier);
    assert(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *publish_bits(void *arg)
{
    for (unsigned i = 0; i < WATCH_ROUNDS; ++i) {
        sync_watch();
        assert(ipc_notify(arg, 1) == OK);
        sync_watch();
    }
    return NULL;
}

static void endpoint_poll(void)
{
    struct pacha_pair_create create = {{{-1, 0, R_SEND}, 1}, R_WAIT | R_RECV | R_DUP};
    struct pacha_pair pair;
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &create, sizeof create,
               &pair, sizeof pair) == OK);
    struct endpoint *from = (struct endpoint *)caller.files.slots[pair.first].cap.object;
    struct endpoint *to = from->peer;
    struct pacha_watch watch = {pair.second, PACHA_READABLE | PACHA_PEER_CLOSED};
    struct pacha_once once = {{EXTRA, 1}, PACHA_FOREVER};
    struct pacha_regs wait = {PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, IN, sizeof once, 0, 0};
    struct sys_context receiver = first;
    put(EXTRA, &watch, sizeof watch);
    put(IN, &once, sizeof once);
    pthread_t worker;
    assert(!pthread_barrier_init(&watch_barrier, NULL, 2));
    assert(!pthread_create(&worker, NULL, publish_bits, from));
    for (unsigned i = 0; i < WATCH_ROUNDS; ++i) {
        sync_watch();
        int64_t result = sys_parallel(&receiver, &wait);
        sync_watch();
        if (result == SYS_PENDING)
            result = sys_parallel(&receiver, NULL);
        assert(result == 1 && !to->source.attached && !caller.files.watch_count);
        uint64_t bits;
        assert(ipc_take(to, 1, &bits, NULL) == OK && bits == 1);
    }
    assert(!pthread_join(worker, NULL));
    assert(!pthread_barrier_destroy(&watch_barrier));

    once.deadline = receiver.now + 1;
    put(IN, &once, sizeof once);
    assert(sys_parallel(&receiver, &wait) == SYS_PENDING);
    assert(wait_expire(receiver.thread, receiver.token, once.deadline) == OK);
    assert(sys_parallel(&receiver, NULL) == TIMEOUT);
    assert(!to->pollers.first && !to->source.attached && !caller.files.watch_count);

    /* 同じ端点を指す別番号のcloseでは取消さず、元の番号の置換では取り消す。 */
    struct pacha_dup dup = {6, 0, R_WAIT};
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_DUP, pair.second, &dup, sizeof dup, NULL, 0) == 6);
    once.deadline = PACHA_FOREVER;
    put(IN, &once, sizeof once);
    assert(sys_parallel(&receiver, &wait) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, 6, NULL, 0, NULL, 0) == OK);
    assert(sys_parallel(&receiver, NULL) == SYS_PENDING);
    int event = run(&second, PACHA_SYS_IO, PACHA_IO_EVENT, -1,
                    &(struct pacha_event_create){.create = {-1, 0, R_DUP | R_WAIT}},
                    sizeof(struct pacha_event_create), NULL, 0);
    assert(event >= 0);
    dup.number = pair.second;
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_REPLACE, event, &dup, sizeof dup, NULL, 0) == OK);
    assert(sys_parallel(&receiver, NULL) == SYS_RELOCK);
    receiver.local = false;
    assert(sys_resume(&receiver) == CANCELLED && !caller.files.watch_count);
    close_fd(event);
    close_fd(pair.second);
    close_fd(pair.first);
    assert(!runtime.live);
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &create, sizeof create,
               &pair, sizeof pair) == OK);
    watch.fd = pair.second;
    put(EXTRA, &watch, sizeof watch);
    put(IN, &once, sizeof once);
    assert(sys_parallel(&receiver, &wait) == SYS_PENDING);
    sys_abort(&receiver);
    assert(!caller.files.watch_count && !receiver.thread->link.source);
    assert(sys_parallel(&receiver, &wait) == SYS_PENDING);
    struct sys_context sender = second;
    struct pacha_regs send = {PACHA_SYS_IPC, PACHA_IPC_SEND | PACHA_INLINE, pair.first, 1, 2, 0, 0};
    assert(sys_parallel(&sender, &send) == OK && sys_parallel(&receiver, NULL) == 1);

    watch.conditions = PACHA_PEER_CLOSED;
    put(EXTRA, &watch, sizeof watch);
    assert(sys_parallel(&receiver, &wait) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, pair.first, NULL, 0, NULL, 0) == OK);
    assert(sys_parallel(&receiver, NULL) == 1 && !caller.files.watch_count);
    close_fd(pair.second);
    assert(!runtime.live);
    puts("300 endpoint poll registration/notification races passed");
}

static void *publish_events(void *arg)
{
    int fd = *(int *)arg;
    for (unsigned i = 0; i < WATCH_ROUNDS; ++i) {
        sync_watch();
        transfer_word(fd, true);
        sync_watch();
    }
    return NULL;
}

/* 編集区間に戻らず、空判定と登録の間に通知を失わないことを確かめる。 */
static void watch_races(void)
{
    int set = new_set(), fd = new_event(0);
    assert(change_watch(set, PACHA_WATCH_ADD, fd, PACHA_EDGE, 123) == OK);
    struct pacha_event event;
    struct pacha_regs next = {PACHA_SYS_WAIT, PACHA_WAIT_NEXT, set, IN, 8, OUT, sizeof event};
    put(IN, &(uint64_t){PACHA_FOREVER}, 8);
    pthread_t worker;
    assert(!pthread_barrier_init(&watch_barrier, NULL, 2));
    assert(!pthread_create(&worker, NULL, publish_events, &fd));
    struct sys_context receiver = first;
    for (unsigned i = 0; i < WATCH_ROUNDS; ++i) {
        sync_watch();
        int64_t result = sys_parallel(&receiver, &next);
        sync_watch();
        if (result == SYS_PENDING)
            result = sys_parallel(&receiver, NULL);
        assert(result == 1);
        assert(user_read(&space, OUT, &event, sizeof event) == OK);
        assert(event.cookie == 123 && event.events == PACHA_READABLE);
        transfer_word(fd, false);
    }
    assert(!pthread_join(worker, NULL));
    assert(!pthread_barrier_destroy(&watch_barrier));
    close_fd(fd);
    close_fd(set);
    assert(!runtime.live);
    puts("300 subscription registration/notification races passed");
}

static unsigned rearm;

static void timer_kick(struct cpu *cpu)
{
    assert(cpu == second.thread->cpu);
    ++rearm;
}

static void waits(void)
{
    struct pacha_alloc a = {{-1, 0, R_READ | R_WAIT | R_CONFIG}, PACHA_MONOTONIC};
    int timer = run(&second, PACHA_SYS_TIME, PACHA_TIME_TIMER, -1, &a, sizeof a, NULL, 0);
    assert(timer == 2);
    second.thread->cpu->kick = timer_kick;
    struct pacha_timer set = {160, 0}, old;
    assert(run(&first, PACHA_SYS_TIME, PACHA_TIME_ARM, timer, &set, sizeof set, &old, sizeof old) == OK);
    assert(rearm == 1 && !old.first);
    set.first = 170;
    assert(run(&first, PACHA_SYS_TIME, PACHA_TIME_ARM, timer, &set, sizeof set, &old, sizeof old) == OK);
    assert(rearm == 1 && old.first == 160);
    set.first = 150;
    assert(run(&first, PACHA_SYS_TIME, PACHA_TIME_ARM, timer, &set, sizeof set, &old, sizeof old) == OK);
    assert(rearm == 2 && old.first == 170);
    second.thread->cpu->kick = NULL;
    struct pacha_create sub = {-1, 0, R_WAIT | R_CANCEL | R_CONTROL};
    int fd = run(&first, PACHA_SYS_WAIT, PACHA_WAIT_BIND, -1, &sub, sizeof sub, NULL, 0);
    assert(fd == 3);
    struct pacha_watch_control ctl = {PACHA_WATCH_ADD, timer, PACHA_READABLE, 0, 42};
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_CONTROL, fd, &ctl, sizeof ctl, NULL, 0) == OK);
    struct pacha_event event;
    uint64_t deadline = 200;
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_NEXT, fd, &deadline, 8, &event, sizeof event) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_WAIT, PACHA_WAIT_CANCEL, fd, NULL, 0, NULL, 0) == OK);
    assert(sys_resume(&first) == CANCELLED);
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_NEXT, fd, &deadline, 8, &event, sizeof event) == SYS_PENDING);
    assert(!io_expire(&first.thread->cpu->deadlines, 150));
    assert(io_expire(&second.thread->cpu->deadlines, 150));
    assert(sys_resume(&first) == 1);
    assert(user_read(&space, OUT, &event, sizeof event) == OK);
    assert(event.cookie == 42 && event.events == PACHA_READABLE);
    close_fd(timer);
    uint64_t poll = 0;
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_NEXT, fd, &poll, 8, &event, sizeof event) == AGAIN);
    close_fd(fd);
    struct pacha_futex_wait wait = {EXTRA + 256, 200, 0, 0};
    struct pacha_wake wake = {wait.address, 1, 0};
    struct sys_context local = second;
    struct pacha_regs fast = {PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, -1, IN, sizeof wake, 0, 0};
    put(IN, &wake, sizeof wake);
    uint64_t before = runtime.next_id;
    assert(sys_parallel(&local, &fast) == 0 && !runtime.collect);
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, -1, &wake, sizeof wake, NULL, 0) == 0);
    fast.rdi = PACHA_FUTEX_WAIT;
    fast.r10 = sizeof wait;
    wait.expected = 1;
    put(IN, &wait, sizeof wait);
    assert(sys_parallel(&local, &fast) == AGAIN);
    wait.expected = 0;
    put(IN, &wait, sizeof wait);
    assert(sys_parallel(&local, &fast) == SYS_RELOCK && runtime.next_id == before);
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    fast.rdi = PACHA_FUTEX_WAKE;
    fast.r10 = sizeof wake;
    put(IN, &wake, sizeof wake);
    assert(sys_parallel(&local, &fast) == SYS_RELOCK && first.pending);
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, -1, &wake, sizeof wake, NULL, 0) == 1);
    assert(sys_resume(&first) == OK && !runtime.futexes.keys && !runtime.live);
}

static struct sys_node *defer_event(void)
{
    /* 別の CPU が保留した Event を残しておく。全件走査が起きると、
     * この候補も消費されるので各操作の回収範囲を検査できる。 */
    struct pacha_event_create event = {.create = {-1, 0, R_READ | R_WRITE}};
    int fd = run(&second, PACHA_SYS_IO, PACHA_IO_EVENT, -1, &event, sizeof event, NULL, 0);
    assert(fd == 2);
    struct sys_context local = second;
    struct pacha_regs close = {PACHA_SYS_FD, PACHA_FD_CLOSE, fd, 0, 0, 0, 0};
    assert(sys_parallel(&local, &close) == OK && local.reap);
    struct sys_node *candidate = runtime.candidates;
    assert(candidate && !runtime.collect);
    return candidate;
}

static void subscription_retirement(void)
{
    struct sys_node *candidate = defer_event();
    int fd = new_event(0);
    struct factory *owner = caller.object.owner;
    uint64_t used = owner->used.bytes;
    int set = new_set();
    assert(change_watch(set, PACHA_WATCH_ADD, fd, 0, 1) == OK);
    transfer_word(fd, true);
    close_fd(set);
    assert(!caller.files.watch_count && owner->used.bytes == used);
    assert(runtime.candidates == candidate && !runtime.collect);
    sys_collect_deferred(&runtime);

    /* 保留中の NEXT の参照がある間は本体の課金を返さない。 */
    struct pacha_event events[PACHA_BATCH];
    used = owner->used.bytes;
    set = new_set();
    assert(next_batch(&second, set, 500, events) == SYS_PENDING);
    close_fd(set);
    assert(owner->used.bytes > used);
    assert(sys_resume(&second) == CLOSED);
    assert(owner->used.bytes == used);
    close_fd(fd);
    assert(!runtime.live);

    /* 子 Factory の最後の利用権を先に閉じると、購読の返却で親の委譲分も戻る。 */
    struct pacha_derive derive = {{32768, 2}, R_USE};
    uint64_t delegated = owner->delegated.bytes;
    int child = run(&first, PACHA_SYS_FACTORY, PACHA_FACTORY_DERIVE, 1,
                    &derive, sizeof derive, NULL, 0);
    assert(child >= 0);
    struct pacha_create create = {child, 0, R_WAIT | R_CONTROL};
    set = run(&first, PACHA_SYS_WAIT, PACHA_WAIT_BIND, -1, &create, sizeof create, NULL, 0);
    assert(set >= 0);
    close_fd(child);
    assert(owner->delegated.bytes == delegated + derive.limit.bytes);
    close_fd(set);
    assert(!runtime.live && owner->delegated.bytes == delegated);
}

static void ipc_retirement(void)
{
    struct sys_node *candidate = defer_event();
    struct pacha_pair_create a = {{{-1, 0, R_CALL}, 1}, R_RECV | R_WAIT | R_DUP};
    struct pacha_pair pair;
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_PAIR, -1, &a, sizeof a, &pair, sizeof pair) == OK);
    /* 監視した番号だけを閉じる。元の端点は以降も受信に使える。 */
    struct pacha_dup dup = {6, 0, R_WAIT};
    assert(run(&first, PACHA_SYS_FD, PACHA_FD_DUP, pair.second, &dup, sizeof dup, NULL, 0) == 6);
    struct pacha_watch alias = {6, PACHA_READABLE};
    struct pacha_once pending = {{EXTRA, 1}, 200};
    put(EXTRA, &alias, sizeof alias);
    assert(run(&second, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &pending, sizeof pending, NULL, 0) == SYS_PENDING);
    close_fd(6);
    assert(runtime.candidates == candidate);
    assert(sys_resume(&second) == CANCELLED && !caller.files.watch_count);
    struct pacha_watch watch = {pair.second, PACHA_READABLE};
    struct pacha_once once = {{EXTRA, 1}, 200};
    put(EXTRA, &watch, sizeof watch);
    assert(run(&second, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    struct pacha_call call = {.receive = {64, 1, 200}};
    struct pacha_delivery out;
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, &call, sizeof call,
               &out, sizeof out) == SYS_PENDING);
    assert(sys_resume(&second) == 1 && runtime.candidates == candidate);
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, &call.receive,
               sizeof call.receive, &out, sizeof out) == OK && out.reply >= 0);

    /* 返信で渡した Memory は送信側の FD を閉じても、受信側の表に残る。 */
    struct pacha_alloc alloc = {{-1, 0, R_READ | R_TRANSFER}, P};
    int mem = run(&second, PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, -1, &alloc, sizeof alloc, NULL, 0);
    assert(mem >= 0);
    struct pacha_message reply = {.count = 1, .fd = {mem}, .rights = {R_READ}};
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_REPLY, out.reply, &reply, sizeof reply, NULL, 0) == OK);
    assert(runtime.candidates == candidate);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, mem, NULL, 0, NULL, 0) == OK);
    assert(runtime.candidates == candidate);
    assert(sys_resume(&first) == OK && runtime.candidates == candidate);
    assert(user_read(&space, OUT, &out, sizeof out) == OK && out.message.count == 1);
    sys_collect_deferred(&runtime);
    close_fd(out.message.fd[0]);
    struct sys_node *endpoint = runtime.live;
    assert(endpoint);

    /* 未配送のまま取り消すと要求内の転送権が最後の参照になる。 */
    mem = run(&second, PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, -1, &alloc, sizeof alloc, NULL, 0);
    assert(mem >= 0);
    call.message = (struct pacha_message){.count = 1, .fd = {mem}, .rights = {R_READ}};
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, &call, sizeof call,
               &out, sizeof out) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, mem, NULL, 0, NULL, 0) == OK);
    assert(runtime.live != endpoint && wait_complete(first.thread, first.token, CANCELLED) == OK);
    assert(sys_resume(&first) == CANCELLED && runtime.live == endpoint);

    /* 返信枠を再利用してから両端を閉じても、その枠を返すまでは解放しない。 */
    call.message = (struct pacha_message){0};
    assert(run(&first, PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, &call, sizeof call,
               &out, sizeof out) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, &call.receive,
               sizeof call.receive, &out, sizeof out) == OK && out.reply >= 0);
    assert(run(&second, PACHA_SYS_FD, PACHA_FD_CLOSE, pair.second, NULL, 0, NULL, 0) == OK);
    assert(sys_resume(&first) == CLOSED);
    close_fd(pair.first);
    assert(runtime.live == endpoint);
    close_fd(out.reply);
    assert(!runtime.live);
}

static void futex_retirement(void)
{
    struct sys_node *candidate = defer_event();
    struct pacha_futex_wait wait = {EXTRA + 256, 200, 0, 0};
    struct pacha_wake wake = {wait.address, 0, 0};
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    assert(!runtime.collect && runtime.candidates == candidate);
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, -1, &wake, sizeof wake, NULL, 0) == 0);
    assert(runtime.futexes.keys && first.thread->waiting_on == runtime.futexes.keys);
    wake.limit = 1;
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, -1, &wake, sizeof wake, NULL, 0) == 1);
    assert(!runtime.futexes.keys && runtime.candidates == candidate);
    /* 最初の待機が復帰する前に同じ語に再登録しても、新しいキーは別の寿命を持つ。 */
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    assert(sys_resume(&first) == OK && runtime.candidates == candidate);
    assert(runtime.futexes.keys && second.thread->waiting_on == runtime.futexes.keys);
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, -1, &wake, sizeof wake, NULL, 0) == 1);
    assert(sys_resume(&second) == OK && runtime.candidates == candidate);
    /* 一人の取消では固定を残し、最後の待機者の期限切れで解除する。 */
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    assert(wait_complete(first.thread, first.token, CANCELLED) == OK);
    assert(sys_resume(&first) == CANCELLED && runtime.candidates == candidate);
    assert(runtime.futexes.keys && second.thread->waiting_on == runtime.futexes.keys);
    assert(wait_expire(second.thread, second.token, wait.deadline) == OK);
    assert(sys_resume(&second) == TIMEOUT && runtime.candidates == candidate);
    assert(!runtime.futexes.keys);
    sys_collect_deferred(&runtime);
    assert(!runtime.live && !runtime.candidates);

    /* 登録前の期限切れと登録後の取消では、起床側に後始末を任せられない。 */
    wait.deadline = first.now;
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == TIMEOUT);
    assert(!runtime.live && !runtime.futexes.keys);
    wait.deadline = 200;
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    assert(wait_complete(first.thread, first.token, CANCELLED) == OK);
    assert(sys_resume(&first) == CANCELLED && !runtime.live && !runtime.futexes.keys);

    /* 待機先の変更後に期限切れになった場合、元のアドレスからは撤去できない。 */
    struct pacha_requeue move = {.from = wait.address, .to = wait.address + 4, .move = 1};
    assert(run(&first, PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, -1, &wait, sizeof wait, NULL, 0) == SYS_PENDING);
    assert(run(&second, PACHA_SYS_FUTEX, PACHA_FUTEX_REQUEUE, -1, &move, sizeof move, NULL, 0) == 1);
    assert(runtime.futexes.keys && !runtime.futexes.keys->next);
    assert(wait_expire(first.thread, first.token, wait.deadline) == OK);
    assert(sys_resume(&first) == TIMEOUT && !runtime.live && !runtime.futexes.keys);
}

static void vm_retirement(void)
{
    struct sys_node *candidate = defer_event();
    struct pacha_mapping map = {END, 2 * P, 0, RW, RW, PACHA_HINT, 1, -1, 0};
    struct pacha_list list = {EXTRA, 1};
    uint64_t addr;
    put(EXTRA, &map, sizeof map);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &addr, 8) == OK);
    assert(runtime.candidates == candidate);
    struct pacha_range r = {addr, 2 * P};
    struct pacha_protect protect = {{addr, P}, VM_READ, 0};
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_PROTECT, 0, &protect, sizeof protect, NULL, 0) == OK);
    assert(runtime.candidates == candidate);
    struct pacha_key key = {{addr, P}, 1};
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_KEY, 0, &key, sizeof key, NULL, 0) == OK);
    assert(runtime.candidates == candidate);
    map.address = addr;
    map.placement = PACHA_REPLACE;
    put(EXTRA, &map, sizeof map);
    struct user_span pin = {0};
    assert(user_pin(&space, addr + P, 8, true, &pin) == OK);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, NULL, 8) == BUSY);
    assert(runtime.candidates == candidate);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, 0, &r, sizeof r, NULL, 0) == BUSY);
    assert(runtime.candidates == candidate);
    user_unpin(&pin);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &addr, 8) == OK);
    assert(addr == r.address && runtime.candidates == candidate);
    put(addr, &addr, sizeof addr);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, 0, &r, sizeof r, NULL, 0) == OK);
    assert(runtime.candidates == candidate);
    sys_collect_deferred(&runtime);
    assert(!runtime.live);

    /* FD が先に閉じられた場合は最後の写像の解除または置換で本体も返す。 */
    for (unsigned replace = 0; replace < 2; ++replace) {
        struct pacha_alloc a = {{-1, 0, R_READ | R_WRITE}, P};
        int mem = run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, -1, &a, sizeof a, NULL, 0);
        assert(mem == 2);
        map = (struct pacha_mapping){END, P, 0, RW, RW, PACHA_FIXED, 0, mem, 0};
        put(EXTRA, &map, sizeof map);
        assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &addr, 8) == OK);
        close_fd(mem);
        assert(runtime.live);
        if (replace) {
            map = (struct pacha_mapping){END, P, 0, RW, RW, PACHA_REPLACE, 1, -1, 0};
            put(EXTRA, &map, sizeof map);
            assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &addr, 8) == OK);
            assert(!runtime.live);
        }
        r = (struct pacha_range){addr, P};
        assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, 0, &r, sizeof r, NULL, 0) == OK);
        assert(!runtime.live);
    }
}

static void zero_page(void)
{
    struct pacha_mapping map = {0, P, 0, RW, RW, PACHA_HINT, 1, -1, 0};
    struct pacha_list list = {EXTRA, 1};
    uint64_t va = UINT64_MAX, value = 42, copy;
    put(EXTRA, &map, sizeof map);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &va, 8) == OK);
    assert(va >= P);
    assert(space_unmap(&space, va, P) == OK);
    map.placement = PACHA_FIXED;
    put(EXTRA, &map, sizeof map);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &va, 8) == OK);
    assert(va == 0);
    struct vm_info info;
    assert(space_query(&space, P - 1, &info) == OK && info.start == 0 && info.id);
    put(0, &value, sizeof value);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &va, 8) == BUSY);
    assert(user_read(&space, 0, &copy, sizeof copy) == OK && copy == value);
    assert(space_protect(&space, 0, P, VM_READ | VM_EXEC) == DENIED);
    map.placement = PACHA_REPLACE;
    put(EXTRA, &map, sizeof map);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &va, 8) == OK);
    assert(va == 0 && user_read(&space, 0, &copy, sizeof copy) == OK && !copy);
    assert(space_unmap(&space, 0, P) == OK);
    assert(user_read(&space, 0, &copy, sizeof copy) == FAULT);
}

static int64_t write_mapped(int fd)
{
    return run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_WRITE_MAPPED, fd, NULL, 0, NULL, 0);
}

static void shared_write_lifetime(void)
{
    struct pacha_alloc a = {{-1, 0, R_READ | R_WRITE | R_DUP | R_INSPECT}, 2 * P};
    int mem = run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, -1, &a, sizeof a, NULL, 0);
    assert(mem == 2 && write_mapped(mem) == 0 && write_mapped(0) == BAD_FD);
    struct pacha_dup dup = {3, 0, R_READ};
    int alias = run(&first, PACHA_SYS_FD, PACHA_FD_DUP, mem, &dup, sizeof dup, NULL, 0);
    assert(alias == 3 && write_mapped(alias) == DENIED);
    close_fd(alias);

    struct pacha_mapping maps[] = {
        {END, 2 * P, 0, RW, RW, PACHA_FIXED, 0, mem, 0},
        {END - P, P, 0, RW, RW, PACHA_FIXED, 1, mem, 0}
    };
    struct pacha_list list = {EXTRA, 2};
    uint64_t addr[2];
    put(EXTRA, maps, sizeof maps);
    /* 二つ目が既存の領域に重なる。最初の予約も取り消されること。 */
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, addr, sizeof addr) == BUSY);
    assert(write_mapped(mem) == 0);
    maps[1].address = END + 2 * P;
    put(EXTRA, maps, sizeof maps);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, addr, sizeof addr) == OK);
    assert(space_protect(&space, END, 2 * P, VM_READ) == OK && write_mapped(mem) == 1);
    struct address_space child;
    assert(space_create(&child, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_clone(&space, &child) == OK);
    assert(space_unmap(&space, END, 2 * P) == OK && write_mapped(mem) == 1);
    assert(space_unmap(&child, END, P) == OK && write_mapped(mem) == 1);
    assert(space_destroy(&child) == OK && write_mapped(mem) == 0);

    /* 書込み可能な私有写像と、読取り上限の共有写像は残ってよい。 */
    maps[0].ceiling = maps[0].protection = VM_READ;
    list.count = 1;
    put(EXTRA, maps, sizeof maps);
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, addr, 8) == OK);
    assert(write_mapped(mem) == 0);
    assert(space_unmap(&space, END, 3 * P) == OK);
    close_fd(mem);
    assert(!runtime.live);
}

static void vm_calls(void)
{
    zero_page();
    struct sys_node *candidate = defer_event();
    struct pacha_value address = {EXTRA};
    put(IN, &address, sizeof address);
    /* 直前の clone で COW になった出力の両ページを、並行経路の検査前に確定する。 */
    struct pacha_region info = {0};
    put(OUT, &info, sizeof info);
    struct sys_context local = first;
    struct pacha_regs query = {PACHA_SYS_MEMORY, PACHA_MEMORY_QUERY, 0, IN, sizeof address, OUT,
                               sizeof(struct pacha_region)};
    assert(sys_parallel(&local, &query) == OK && !runtime.collect);
    assert(user_read(&space, OUT, &info, sizeof info) == OK && info.start <= EXTRA && EXTRA < info.end);

    struct pacha_alloc a = {{-1, 0, R_PAGER | R_READ | R_WRITE}, P};
    int mem = run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, -1, &a, sizeof a, NULL, 0);
    a = (struct pacha_alloc){{-1, 0, R_BIND | R_RECV | R_SUPPLY}, 2};
    int pager = run(&first, PACHA_SYS_PAGER, PACHA_PAGER_CREATE, -1, &a, sizeof a, NULL, 0);
    assert(mem == 2 && pager == 3);
    struct pacha_attachment attach = {mem, 0, 0, P, 123};
    assert(run(&first, PACHA_SYS_PAGER, PACHA_PAGER_ATTACH, pager, &attach, sizeof attach, NULL, 0) == OK);
    struct pacha_mapping map = {END, P, 0, RW, RW, PACHA_FIXED, 0, mem, 0};
    put(EXTRA, &map, sizeof map);
    struct pacha_list list = {EXTRA, 1};
    uint64_t addr, id, deadline = 200;
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, 0, &list, sizeof list, &addr, 8) == OK);
    assert(addr == END);
    struct pacha_fault fault;
    assert(run(&second, PACHA_SYS_PAGER, PACHA_PAGER_RECEIVE, pager, &deadline, 8,
               &fault, sizeof fault) == SYS_PENDING);
    assert(space_fault(&space, addr, VM_READ, &id) == AGAIN && id);
    assert(sys_resume(&second) == OK && runtime.candidates == candidate);
    sys_collect_deferred(&runtime);
    assert(user_read(&space, OUT, &fault, sizeof fault) == OK);
    assert(fault.cookie == 123 && fault.id == id && fault.bytes == P);
    /* リストやそのデータを読めない場合に要求を消費しない。 */
    struct pacha_supply batch = {id, 0, mem, PACHA_SHARE_BATCH};
    assert(run(&first, PACHA_SYS_PAGER, PACHA_PAGER_SUPPLY, pager,
               &batch, sizeof batch, NULL, 0) == FAULT);
    batch.offset = EXTRA;
    struct pacha_list offsets = {0, 1};
    put(EXTRA, &offsets, sizeof offsets);
    assert(run(&first, PACHA_SYS_PAGER, PACHA_PAGER_SUPPLY, pager,
               &batch, sizeof batch, NULL, 0) == FAULT);
    offsets.count = PACHA_BATCH + 1;
    put(EXTRA, &offsets, sizeof offsets);
    assert(run(&first, PACHA_SYS_PAGER, PACHA_PAGER_SUPPLY, pager,
               &batch, sizeof batch, NULL, 0) == LIMIT);

    struct pacha_failure fail = {id, IO, 0};
    assert(run(&first, PACHA_SYS_PAGER, PACHA_PAGER_FAIL, pager, &fail, sizeof fail, NULL, 0) == OK);
    struct pacha_range r = {addr, P};
    assert(run(&first, PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, 0, &r, sizeof r, NULL, 0) == OK);
    close_fd(mem);
    close_fd(pager);
    assert(!runtime.live);
}

static void execution(void)
{
    struct pacha_new_task a = {{-1, 0, R_SPAWN | R_INSPECT | R_CONTROL}, -1, 0, {0, 0}};
    struct pacha_initial_fd bad[2] = {{-1, 0, R_INSPECT}, {-1, 0, R_INSPECT}};
    put(EXTRA, bad, sizeof bad);
    a.initial = (struct pacha_list){EXTRA, 2};
    uint64_t used = owner.used.bytes;
    assert(run(&first, PACHA_SYS_TASK, PACHA_TASK_CREATE, 0, &a, sizeof a, NULL, 0) == BUSY);
    assert(!runtime.live && owner.used.bytes == used);
    a.initial = (struct pacha_list){0};
    int t = run(&first, PACHA_SYS_TASK, PACHA_TASK_CREATE, 0, &a, sizeof a, NULL, 0);
    assert(t == 2);
    uint64_t cpus = 2;
    put(EXTRA, &cpus, 8);
    struct pacha_new_thread b = {{-1, 0, R_START | R_CONTEXT | R_CONTROL | R_SCHEDULE | R_INSPECT},
                                 BASE, END, {EXTRA, 1}};
    int thread = run(&first, PACHA_SYS_THREAD, PACHA_THREAD_CREATE, t, &b, sizeof b, NULL, 0);
    assert(thread == 3);
    struct pacha_context_io q = {0};
    struct pacha_context context;
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, thread, &q, sizeof q,
               &context, sizeof context) == OK && context.rip == BASE);
    q.context = context;
    q.context.rflags |= 0x3000;
    q.write = 1;
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, thread, &q, sizeof q,
               &context, sizeof context) == INVALID);
    struct pacha_sched_set sched = {PACHA_WEIGHT, 2048, {0, 0}};
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_SCHED_SET, thread, &sched, sizeof sched,
               NULL, 0) == DENIED);
    sched.weight = 256;
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_SCHED_SET, thread, &sched, sizeof sched,
               NULL, 0) == OK);
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_START, thread, NULL, 0, NULL, 0) == OK);
    /* CPU 0からCPU 1の重みを変更する。旧重みで実行したユーザー区間が
     * 制御側のカーネル時間に紛れず、実行権が移動しないことを確認する。 */
    struct cpu *remote = &runtime.scheduler->cpus[1];
    struct thread *worker = (struct thread *)caller.files.slots[thread].cap.object;
    uint64_t token;
    assert(sched_save(remote, YIELD, first.now - 5, true, &token) == OK);
    assert(sched_saved(remote, token) == OK);
    assert(sched_dispatch(remote, first.now - 5) == OK && remote->current == worker);
    remote->in_user = true;
    uint64_t index = remote->id;
    struct pacha_system_usage snapshot;
    uint64_t previous = remote->user_ns;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_USAGE, -1, &index, sizeof index,
               &snapshot, sizeof snapshot) == OK);
    assert(snapshot.user_ns == previous + 5 && remote->user_ns == previous);
    assert(!worker->user_ns && remote->since == first.now - 5);
    sched.weight = 512;
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_SCHED_SET, thread, &sched, sizeof sched,
               NULL, 0) == OK);
    assert(worker->user_ns == 5 && worker->kernel_ns == 0 && worker->vruntime == 20);
    assert(worker->weight == 512 && remote->current == worker);
    struct pacha_reason reason = {42, 0};
    assert(run(&first, PACHA_SYS_THREAD, PACHA_THREAD_KILL, thread, &reason, sizeof reason,
               NULL, 0) == OK);
    assert(worker->exiting && worker->state == RUNNING);
    remote->in_user = false;
    assert(sched_save(remote, EXIT_THREAD, first.now, false, &token) == OK);
    assert(sched_saved(remote, token) == OK && sched_dispatch(remote, first.now) == OK);
    assert(remote->current == second.thread);
    second.now = first.now;
    sys_collect(&runtime);
    struct pacha_task_info info;
    assert(run(&first, PACHA_SYS_TASK, PACHA_TASK_INSPECT, t, NULL, 0, &info, sizeof info) == OK);
    assert(info.state == PACHA_FINISHED && info.result == 42);
    close_fd(thread);
    close_fd(t);
    assert(!runtime.live);
    int child = run(&first, PACHA_SYS_TASK, PACHA_TASK_CLONE, 0, &a.create, sizeof a.create, NULL, 0);
    assert(child == 2);
    close_fd(child);
    assert(!runtime.live);
}

static struct pacha_job_info job_info(int fd)
{
    struct pacha_job_info info;
    assert(run(&first, PACHA_SYS_JOB, PACHA_JOB_QUERY, fd, NULL, 0, &info, sizeof info) == OK);
    return info;
}

static void jobs(void)
{
    uint64_t before = owner.used.bytes;
    assert(job_root(&runtime, &caller, 2) == OK);
    struct pacha_create create = {-1, 0, R_USE | R_DELEGATE | R_INSPECT | R_CONTROL | R_WAIT};
    int branch = run(&first, PACHA_SYS_JOB, PACHA_JOB_CREATE, 2, &create, sizeof create, NULL, 0);
    int leaf = run(&first, PACHA_SYS_JOB, PACHA_JOB_CREATE, branch, &create, sizeof create, NULL, 0);
    assert(branch >= 0 && leaf >= 0 && job_info(branch).children == 1);
    int set = new_set();
    struct pacha_watch_control add = {PACHA_WATCH_ADD, branch, PACHA_EXITED, PACHA_ONESHOT, 42};
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_CONTROL, set, &add, sizeof add, NULL, 0) == OK);
    struct pacha_event events[PACHA_BATCH];
    assert(next_batch(&first, set, 0, events) == AGAIN);
    struct pacha_watch watch = {branch, PACHA_EXITED};
    put(EXTRA, &watch, sizeof watch);
    struct pacha_once once = {{EXTRA, 1}, 0};
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == AGAIN);

    /* USEだけで祖先や兄弟に出られないことを、同じFD表で始点を替えて検査する。 */
    int sibling = run(&first, PACHA_SYS_JOB, PACHA_JOB_CREATE, 2, &create, sizeof create, NULL, 0);
    assert(sibling >= 0);
    struct sys_context selection = first;
    struct job *base = (struct job *)caller.files.slots[branch].cap.object;
    selection.in.new_task.job = sibling;
    assert(job_select(&selection, &base) == DENIED);
    selection.in.new_task.job = 2;
    assert(job_select(&selection, &base) == DENIED);
    selection.in.new_task.job = leaf;
    assert(job_select(&selection, &base) == OK);
    close_fd(sibling);

    struct pacha_new_task task = {.create = {-1, 0, R_INSPECT}, .job = leaf};
    int child = run(&first, PACHA_SYS_TASK, PACHA_TASK_CREATE, 0, &task, sizeof task, NULL, 0);
    assert(child >= 0 && job_info(leaf).tasks == 1);
    once.deadline = UINT64_MAX;
    assert(run(&second, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == SYS_PENDING);
    struct pacha_reason reason = {37, 0};
    assert(run(&first, PACHA_SYS_JOB, PACHA_JOB_TERMINATE, branch, &reason, sizeof reason, NULL, 0) == OK);
    sys_recheck_pending(&runtime);
    assert(second.thread->wait.state == DONE && sys_resume(&second) == 1);
    once.deadline = 0;
    assert(run(&first, PACHA_SYS_WAIT, PACHA_WAIT_ONCE, -1, &once, sizeof once, NULL, 0) == 1);
    assert(next_batch(&first, set, 0, events) == 1);
    assert(events[0].events == PACHA_EXITED && events[0].cookie == 42);
    assert(next_batch(&first, set, 0, events) == AGAIN);
    close_fd(set);
    reason.reason = 99;
    assert(run(&first, PACHA_SYS_JOB, PACHA_JOB_TERMINATE, leaf, &reason, sizeof reason, NULL, 0) == OK);
    assert(job_info(leaf).reason == 37 && job_info(leaf).state == PACHA_JOB_TERMINATED);
    assert(job_info(branch).children == 0 && job_info(2).state == PACHA_JOB_ACTIVE);
    assert(run(&first, PACHA_SYS_TASK, PACHA_TASK_CREATE, 0, &task, sizeof task, NULL, 0) == CLOSED);
    assert(run(&first, PACHA_SYS_JOB, PACHA_JOB_CREATE, branch, &create, sizeof create, NULL, 0) == CLOSED);
    close_fd(child);
    close_fd(leaf);
    close_fd(branch);

    create.rights = R_INSPECT | R_DELEGATE;
    int restricted = run(&first, PACHA_SYS_JOB, PACHA_JOB_CREATE, 2, &create, sizeof create, NULL, 0);
    assert(restricted >= 0);
    task.job = restricted;
    assert(run(&first, PACHA_SYS_TASK, PACHA_TASK_CREATE, 0, &task, sizeof task, NULL, 0) == DENIED);
    create.rights |= R_CONTROL;
    assert(run(&first, PACHA_SYS_JOB, PACHA_JOB_CREATE, restricted, &create, sizeof create, NULL, 0) == DENIED);
    close_fd(restricted);
    assert(!job_info(2).children);
    close_fd(2);
    /* この試験の呼出元だけはsys_nodeの外で管理している。 */
    job_leave(&caller);
    sys_collect(&runtime);
    assert(!runtime.live && owner.used.bytes == before);
}

void test_syscall(void)
{
    vm_setup();
    struct scheduler scheduler;
    struct cpu cpus[2];
    sched_init(&scheduler, cpus, 2);
    assert(sys_init(&runtime, &pool, &scheduler) == OK);
    assert(space_create(&space, &pool, &owner, NULL, 0, NULL) == OK);
    struct vm_region region = {.address = BASE, .length = 6 * P, .protection = RW,
                               .ceiling = RW, .private = true};
    uint64_t addr;
    assert(space_map(&space, &region, 1, &addr) == OK);
    assert(task_create(&caller, &owner) == OK && task_attach_space(&caller, &space) == OK);
    struct fd_entry slots[16];
    assert(fd_grow(&caller.files, &owner, slots, 16) == OK);
    struct capability cap;
    assert(cap_create(&caller.object, R_SPAWN | R_MAP | R_INSPECT, &cap) == OK);
    assert(fd_install(&caller.files, 0, &cap, 0) == OK);
    assert(cap_create(&owner.object, R_DELEGATE, &cap) == OK);
    assert(fd_install(&caller.files, 1, &cap, 0) == OK);
    for (int i = 0; i < 2; ++i) {
        assert(thread_create(&th[i], &caller, &owner, ALL_CPUS) == OK);
        assert(thread_add_start(&th[i]) == OK && thread_start(&cpus[i], &th[i]) == OK);
        thread_drop_start(&th[i]);
        assert(sched_dispatch(&cpus[i], 0) == OK);
    }
    first = (struct sys_context){.runtime = &runtime, .thread = th, .now = 100, .task_id = 1, .thread_id = 1};
    second = first;
    second.thread = th + 1;
    second.thread_id = 2;
    malformed();
    platform_boundary();
    resources();
    channels();
    endpoint_watches();
    endpoint_poll();
    stream_watches();
    targeted_wakes();
    peer_closure();
    watch_batches();
    shared_waits();
    watch_races();
    waits();
    subscription_retirement();
    ipc_retirement();
    futex_retirement();
    vm_retirement();
    shared_write_lifetime();
    vm_calls();
    /* 通常の実行試験はFD番号と回収対象を固定するため、親だけを試験側で持つ。 */
    struct job parent = {.info.state = PACHA_JOB_ACTIVE};
    object_init(&parent.object, OBJ_JOB, &owner);
    assert(job_join(&parent, &caller) == OK);
    execution();
    assert(parent.info.tasks == 1);
    job_leave(&caller);
    assert(!parent.info.tasks && object_put(&parent.object));
    test_devices(&first);
    jobs();
    /* 他Threadからの終了要求が復帰より先でも、最後の後始末まで保持する。 */
    uint64_t deadline = 1000, save;
    assert(run(&second, PACHA_SYS_WAIT, PACHA_WAIT_SLEEP, -1, &deadline, 8, NULL, 0) == SYS_PENDING);
    assert(sched_save(&cpus[1], PARK, 180, true, &save) == OK && sched_saved(&cpus[1], save) == OK);
    /* 休止中に割り込みがネストしても、進行中の区間は一度だけ数える。 */
    struct pacha_system_usage usage;
    uint64_t remote = 1, idle = cpus[1].idle_ns, irq = cpus[1].irq_ns;
    first.now = 190;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_USAGE, -1, &remote, sizeof remote,
               &usage, sizeof usage) == OK);
    assert(usage.idle_ns == idle + 10 && cpus[1].idle_ns == idle);
    assert(sched_irq_enter(&cpus[1], 190, true) == OK);
    assert(sched_irq_enter(&cpus[1], 192, true) == OK);
    first.now = 195;
    assert(run(&first, PACHA_SYS_SYSTEM, PACHA_SYSTEM_USAGE, -1, &remote, sizeof remote,
               &usage, sizeof usage) == OK);
    assert(usage.idle_ns == idle + 10 && usage.irq_ns == irq + 5);
    assert(sched_irq_leave(&cpus[1], 196) == OK && sched_irq_leave(&cpus[1], 200) == OK);
    assert(cpus[1].irq_ns == irq + 10);
    assert(thread_exit(&th[1], 0) == OK && th[1].state == DEAD && th[1].object.refs == 2);
    assert(sys_resume(&second) == SYS_EXITED && th[1].object.refs == 1);
    release_thread(&th[1]);
    close_fd(1);
    close_fd(0);
    assert(task_exit(&caller, 0) == OK);
    assert(sched_save(cpus, EXIT_THREAD, 250, true, &save) == OK);
    assert(sched_saved(cpus, save) == OK);
    release_thread(th);
    release_task(&caller);
    vm_teardown();
    puts("Phase 4 ABI, user copy and dispatch tests passed");
}
