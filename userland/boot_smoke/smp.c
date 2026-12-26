#include "test.h"

/* 同じTaskのThreadは制御ページを共有し、スタックは別のページに置く。 */
enum { SCRATCH = 0x2000000, STACK_SIZE = 0x4000, LENGTH = 6 * STACK_SIZE };
struct control {
    uint32_t turn, apic[2], inspected, changed, clients, spinning;
    int timer;
};
static struct control *const shared = (void *)SCRATCH;

static uintptr_t stack(unsigned i)
{
    return SCRATCH + (i + 2) * STACK_SIZE;
}

static void map(uintptr_t start, uint64_t bytes)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping region = {start, bytes, 0, rw, rw, PACHA_FIXED, 1, NONE, 0};
    struct pacha_list list = {(uintptr_t)&region, 1};
    uint64_t va;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == 0);
    REQUIRE(va == start);
}

static void unmap(uintptr_t start, uint64_t bytes)
{
    struct pacha_range range = {start, bytes};
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(range), EMPTY) == 0);
}

static unsigned apic_id(void)
{
    uint32_t a = 1, b;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b) : : "ecx", "edx");
    return b >> 24;
}

static _Noreturn void spinner(unsigned id)
{
    uint64_t values[] = {100 + id, 200 + id};
    tls(values);
    shared->apic[id] = apic_id();
    /* 同じCPUに固定した二本が交互にしか進めない。ループ内にシステムコールは
     * なく、割込みを挟んでもRCX・R11・XMM15は元の値を保持する必要がある。 */
    for (unsigned turn = id; turn < 8; turn += 2) {
        uint64_t cookie = (uintptr_t)values, cx, r11, xmm;
        __asm__ volatile("mov %[cookie], %%rcx; mov %[cookie], %%r11; movq %%rcx, %%xmm15;"
                         "1: pause; cmpl %[turn], %[word]; jne 1b;"
                         "movq %%xmm15, %[simd]; mov %%r11, %[flags]"
                         : "=&c"(cx), [simd]"=r"(xmm), [flags]"=r"(r11)
                         : [cookie]"r"(cookie), [turn]"r"(turn), [word]"m"(shared->turn)
                         : "r11", "xmm15", "cc", "memory");
        REQUIRE(cx == cookie && r11 == cookie && xmm == cookie);
        verify(100 + id, 200 + id);
        __atomic_store_n(&shared->turn, turn + 1, __ATOMIC_RELEASE);
    }
    finish(0);
}

enum { CURRENT = 0x3000000, PREVIOUS = CURRENT + 4096, CHANGES = 8 };
static volatile uint64_t *const page = (void *)CURRENT;
static volatile uint64_t *const old_page = (void *)PREVIOUS;

static void await(uint32_t *flag, unsigned value)
{
    while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) != value)
        __asm__ volatile("pause");
}

static _Noreturn void reader(void)
{
    shared->apic[1] = apic_id();
    for (unsigned i = 1; i <= CHANGES; ++i) {
        REQUIRE(*page == i);
        __atomic_store_n(&shared->inspected, i, __ATOMIC_RELEASE);
        /* 再開まで他のページで待つ。自身からカーネルへ入って古いTLBを捨てない。 */
        await(&shared->changed, i);
        REQUIRE(*page == i + 1 && *old_page == i);
    }
    finish(0);
}

static _Noreturn void remap(void)
{
    struct pacha_move move = {{CURRENT, 4096}, PREVIOUS};
    for (unsigned i = 1; i <= CHANGES; ++i) {
        await(&shared->inspected, i);
        if (i > 1)
            unmap(PREVIOUS, 4096);
        /* 古い物理ページを別のVAで保持し、同じフレームの再割当による偽の成功を防ぐ。 */
        uint64_t dest;
        REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MOVE, SELF, INPUT(move), OUTPUT(dest)) == 0);
        REQUIRE(dest == PREVIOUS);
        map(CURRENT, 4096);
        REQUIRE(!*page);
        *page = i + 1;
        __atomic_store_n(&shared->changed, i, __ATOMIC_RELEASE);
    }
    finish(0);
}

static void shootdown(void)
{
    map(CURRENT, 4096);
    *page = 1;
    int r = spawn_on(SELF, (uintptr_t)reader, stack(0), 0, 2);
    int w = spawn_on(SELF, (uintptr_t)remap, stack(1), 0, 1);
    join(r, 0);
    join(w, 0);
    REQUIRE(shared->apic[0] != shared->apic[1]);
    unmap(CURRENT, 8192);
}

static struct pacha_pair pair(void)
{
    struct pacha_pair_create args = {
        {{NONE, 0, PACHA_R_CALL | PACHA_R_INSPECT | PACHA_R_TRANSFER}, 2}, PACHA_R_RECV
    };
    _Alignas(8) struct pacha_pair result;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, INPUT(args), OUTPUT(result)) == 0);
    return result;
}

static void close_fd(int fd)
{
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY) == 0);
}

/* 共有元の先頭ページだけを破棄する。同期用の次ページは別Taskの両方に残る。 */
static uint32_t *const phase = (void *)(CURRENT + 4096);

static _Noreturn void alias_reader(int memory)
{
    close_fd(memory);
    REQUIRE(*page == 17);
    __atomic_store_n(phase, 1, __ATOMIC_RELEASE);
    await(phase, 2);
    REQUIRE(*page == 0);
    *page = 93;
    __atomic_store_n(phase, 3, __ATOMIC_RELEASE);
    finish(0);
}

static _Noreturn void discard(int memory)
{
    await(phase, 1);
    struct pacha_range range = {0, 4096};
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_DISCARD, memory, INPUT(range), EMPTY) == 0);
    __atomic_store_n(phase, 2, __ATOMIC_RELEASE);
    await(phase, 3);
    REQUIRE(*page == 93);
    finish(0);
}

static void aliases(void)
{
    unsigned rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DISCARD;
    struct pacha_alloc args = {{NONE, 0, rights}, 8192};
    int memory = invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, NONE, INPUT(args), EMPTY);
    REQUIRE(memory >= 0);
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping region = {CURRENT, 8192, 0, rw, rw, PACHA_FIXED, 0, memory, 0};
    struct pacha_list list = {(uintptr_t)&region, 1};
    uint64_t va;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == 0);
    REQUIRE(va == CURRENT);
    *page = 17;
    __atomic_store_n(phase, 0, __ATOMIC_RELEASE);
    struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN | PACHA_R_CONTROL};
    int child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
    REQUIRE(child >= 0);
    int remote = spawn_on(child, (uintptr_t)alias_reader, stack(0), memory, 2);
    await(phase, 1);
    struct pacha_range sync = {CURRENT, UINT64_MAX};
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_BARRIER, child, INPUT(sync), EMPTY) == PACHA_INVALID);
    sync.bytes = 4096;
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_BARRIER, SELF, INPUT(sync), EMPTY) == PACHA_DENIED);
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_BARRIER, child, INPUT(sync), EMPTY) == 0);
    int local = spawn_on(SELF, (uintptr_t)discard, stack(1), memory, 1);
    join(remote, 0);
    join(local, 0);
    close_fd(child);
    close_fd(memory);
    REQUIRE(*page == 93);
    unmap(CURRENT, 8192);
}

static struct pacha_delivery receive(int endpoint)
{
    struct pacha_receive args = {64, 1, PACHA_FOREVER};
    struct pacha_delivery d;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, endpoint, INPUT(args), OUTPUT(d)) == 0);
    REQUIRE(d.reply >= 0);
    return d;
}

static uint64_t monotonic(void)
{
    struct pacha_value clock = {PACHA_MONOTONIC};
    struct pacha_time time;
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, INPUT(clock), OUTPUT(time)) == 0);
    return time.ns;
}

static _Noreturn void spin_until_killed(void)
{
    REQUIRE(apic_id() == shared->apic[1]);
    struct pacha_alloc a = {{NONE, 0, PACHA_R_WAIT | PACHA_R_CONFIG}, PACHA_MONOTONIC};
    shared->timer = invoke(PACHA_SYS_TIME, PACHA_TIME_TIMER, NONE, INPUT(a), EMPTY);
    REQUIRE(shared->timer >= 0);
    __atomic_store_n(&shared->spinning, 1, __ATOMIC_RELEASE);
    /* これ以降は自発的にカーネルへ入らない。遠隔から設定されるタイマーと
     * 単発タイマーの満了後の終了要求は、それぞれ別の割込みで処理される。 */
    for (;;)
        __asm__ volatile("pause");
}

static _Noreturn void kill_remote(int thread)
{
    REQUIRE(apic_id() == shared->apic[0]);
    await(&shared->spinning, 1);
    struct pacha_timer setting = {monotonic() + 2000000, 0}, old;
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_ARM, shared->timer, INPUT(setting), OUTPUT(old)) == 0);
    REQUIRE(!old.first);
    _Alignas(8) struct pacha_watch watch = {shared->timer, PACHA_READABLE};
    struct pacha_once once = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
    REQUIRE(invoke(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, NONE, INPUT(once), EMPTY) == 1);
    REQUIRE(monotonic() >= setting.first);
    close_fd(shared->timer);
    _Alignas(8) struct pacha_reason reason = {PACHA_CANCELLED, 0};
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_KILL, thread, INPUT(reason), EMPTY) == 0);
    finish(0);
}

static void remote_exit(void)
{
    int worker = spawn_on(SELF, (uintptr_t)spin_until_killed, stack(0), 0, 2);
    int killer = spawn_on(SELF, (uintptr_t)kill_remote, stack(1), worker, 1);
    join(worker, PACHA_CANCELLED);
    join(killer, 0);
}

static _Noreturn void timed_client(int endpoint)
{
    struct pacha_call call = {.receive = {1, 0, PACHA_FOREVER}};
    struct pacha_delivery d;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call), OUTPUT(d)) == PACHA_CLOSED);
    REQUIRE(d.flags == PACHA_DELIVERED);
    /* 前の配送済み要求と同じThread・同じ端点で、今度は受信者を置かない。
     * タイムアウトが後続の待機を取り消したり、前の配送を引き継いだりしてはいけない。 */
    call.receive.deadline = monotonic() + 2000000;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call), OUTPUT(d)) == PACHA_TIMEOUT);
    REQUIRE(!d.flags && monotonic() >= call.receive.deadline);
    struct pacha_take take = {4, PACHA_FOREVER};
    struct pacha_value bits;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, endpoint, INPUT(take), OUTPUT(bits)) == 0);
    REQUIRE(bits.value == 4);
    finish(0);
}

static void cancellation(void)
{
    struct pacha_pair_create args = {
        {{NONE, 0, PACHA_R_CALL | PACHA_R_WAIT}, 1}, PACHA_R_RECV | PACHA_R_SEND
    };
    _Alignas(8) struct pacha_pair ends;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, INPUT(args), OUTPUT(ends)) == 0);
    int worker = spawn_on(SELF, (uintptr_t)timed_client, stack(0), ends.first, cpu_count() > 1 ? 2 : 1);
    struct pacha_delivery d = receive(ends.second);
    close_fd(d.reply);
    struct pacha_value bits = {4};
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_NOTIFY, ends.second, INPUT(bits), EMPTY) == 0);
    join(worker, 0);
    struct pacha_receive poll = {64, 0, 0};
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, ends.second, INPUT(poll), OUTPUT(d)) == PACHA_AGAIN);
    close_fd(ends.first);
    close_fd(ends.second);
}

/* 返信を待つ間に許可CPUを変更する。論理番号とAPIC IDの一致には依存しない。 */
static _Noreturn void migrant(int endpoint)
{
    uint64_t values[] = {111, 222};
    tls(values);
    struct pacha_call call = {.message = {.size = 1}, .receive = {1, 0, PACHA_FOREVER}};
    for (unsigned i = 0; i < 8; ++i) {
        call.message.data[0] = apic_id();
        struct pacha_delivery d;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call), OUTPUT(d)) == 0);
        REQUIRE(d.message.size == 1 && d.message.data[0] == apic_id());
        REQUIRE(call.message.data[0] != apic_id());
        verify(111, 222);
    }
    finish(0);
}

static void migrate(void)
{
    struct pacha_pair ends = pair();
    int worker = spawn_on(SELF, (uintptr_t)migrant, stack(0), ends.first, 3);
    for (unsigned i = 0; i < 8; ++i) {
        struct pacha_delivery d = receive(ends.second);
        unsigned dest = d.message.data[0] == shared->apic[0] ? 1 : 0;
        uint64_t mask[PACHA_BATCH] = {1u << dest};
        struct pacha_sched_set set = {PACHA_AFFINITY, 0, {(uintptr_t)mask, (cpu_count() + 63) / 64}};
        int result;
        /* 受信が相手の退避完了より早ければ、実行権を返すまで変更できない。 */
        while ((result = invoke(PACHA_SYS_THREAD, PACHA_THREAD_SCHED_SET, worker, INPUT(set), EMPTY)) == PACHA_BUSY)
            REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_YIELD, NONE, EMPTY, EMPTY) == 0);
        REQUIRE(result == 0);
        d.message.data[0] = shared->apic[dest];
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_REPLY, d.reply, INPUT(d.message), EMPTY) == 0);
    }
    join(worker, 0);
    close_fd(ends.first);
    close_fd(ends.second);
}

enum { MESSAGES = 32 };

static _Noreturn void service(int endpoint)
{
    struct pacha_delivery d = receive(endpoint);
    for (unsigned i = 0; i < MESSAGES; ++i) {
        REQUIRE(d.message.size == 2 && d.message.data[0] == i && d.message.data[1] != apic_id());
        REQUIRE(d.reply >= 0 && !d.message.count);
        struct pacha_reply_receive next = {
            .call = {.message = {.data = {i, apic_id()}, .size = 2}, .receive = {64, 1, PACHA_FOREVER}},
            .reply = d.reply
        };
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_REPLY_RECEIVE, endpoint, INPUT(next), OUTPUT(d)) == 0);
        REQUIRE(d.flags == PACHA_REPLIED);
    }
    /* 最後の一往復は相手の表に予約したFDを使い、権限を縮めて送り返す。 */
    REQUIRE(d.message.count == 1 && d.message.rights[0] == (PACHA_R_INSPECT | PACHA_R_TRANSFER));
    d.message.rights[0] = PACHA_R_INSPECT;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_REPLY, d.reply, INPUT(d.message), EMPTY) == 0);
    close_fd(d.message.fd[0]);
    finish(0);
}

static _Noreturn void client(int endpoint)
{
    unsigned pairs = cpu_count() >= 4 ? 2 : 1;
    __atomic_add_fetch(&shared->clients, 1, __ATOMIC_ACQ_REL);
    await(&shared->clients, pairs);
    struct pacha_call call = {.message = {.size = 2}, .receive = {64, 0, PACHA_FOREVER}};
    struct pacha_delivery d;
    for (unsigned i = 0; i < MESSAGES; ++i) {
        call.message.data[0] = i;
        call.message.data[1] = apic_id();
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call), OUTPUT(d)) == 0);
        REQUIRE(d.flags == PACHA_DELIVERED && d.message.size == 2);
        REQUIRE(d.message.data[0] == i && d.message.data[1] != apic_id());
    }
    call.message.count = call.receive.fds = 1;
    call.message.fd[0] = endpoint;
    call.message.rights[0] = PACHA_R_INSPECT | PACHA_R_TRANSFER;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call), OUTPUT(d)) == 0);
    REQUIRE(d.message.count == 1 && d.message.rights[0] == PACHA_R_INSPECT);
    struct pacha_fd_info info;
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, d.message.fd[0], EMPTY, OUTPUT(info)) == 0);
    REQUIRE(info.type == PACHA_ENDPOINT && info.rights == PACHA_R_INSPECT);
    close_fd(d.message.fd[0]);
    finish(0);
}

static void reserve_fds(unsigned count)
{
    struct pacha_table_info table;
    struct pacha_value capacity = {0};
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_TABLE, NONE, INPUT(capacity), OUTPUT(table)) == 0);
    capacity.value = table.capacity - table.free + count;
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_TABLE, NONE, INPUT(capacity), OUTPUT(table)) == 0);
}

static void conversations(void)
{
    unsigned pairs = cpu_count() >= 4 ? 2 : 1;
    /* 各組が端点二つ、Thread二つ、返信先のFD一つを同時に使う。
     * 起動時の管理FDの数に依存せず、clone用の一枠も先に確保する。 */
    reserve_fds(1 + 5 * pairs);

    struct pacha_pair ends[2];
    int servers[2], clients[2];
    for (unsigned i = 0; i < pairs; ++i)
        ends[i] = pair();
    struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN};
    int child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
    REQUIRE(child >= 0);
    for (unsigned i = 0; i < pairs; ++i) {
        unsigned cpu = 2 * i;
        servers[i] = spawn_on(child, (uintptr_t)service, stack(i), ends[i].second, 2u << cpu);
        clients[i] = spawn_on(SELF, (uintptr_t)client, stack(i), ends[i].first, 1u << cpu);
    }
    for (unsigned i = 0; i < pairs; ++i) {
        join(servers[i], 0);
        join(clients[i], 0);
        close_fd(ends[i].first);
        close_fd(ends[i].second);
    }
    close_fd(child);
}

#ifdef STRESS_ROUNDS
/* 親が同じ番地で次の組を作れるように、各組の終了時に全員のFDを回収する。
 * 一組の中では複数のTaskが同じ端点とイベントを別々のCPUから操作する。 */
enum { GROUP_ROUNDS = 256, MAX_WORKERS = 8, EDGE = 0x3fff000 };
struct load {
    int event, endpoint;
    unsigned rounds, marker;
};
static struct load *const load = (void *)SCRATCH;

static void transfer_count(int fd, unsigned op, uint64_t *value)
{
    struct pacha_range part = {(uintptr_t)value, sizeof *value};
    struct pacha_list list = {(uintptr_t)&part, 1};
    REQUIRE(invoke(PACHA_SYS_IO, op, fd, INPUT(list), EMPTY) == 8);
}

static _Noreturn void load_worker(unsigned cpu)
{
    REQUIRE(!load->marker);
    load->marker = cpu + 1;
    struct pacha_dup dup = {0, 0, PACHA_R_WRITE};
    struct pacha_call call = {.message = {.size = 2}, .receive = {64, 0, PACHA_FOREVER}};
    for (unsigned i = 0; i < load->rounds; ++i) {
        int copy = invoke(PACHA_SYS_FD, PACHA_FD_DUP, load->event, INPUT(dup), EMPTY);
        REQUIRE(copy >= 0);
        uint64_t one = 1;
        transfer_count(copy, PACHA_IO_WRITE, &one);
        close_fd(copy);
        if (i % 16 == 0) {
            /* 2MiBの境界をまたぐ異なる葉を繰り返し返し、再利用時の内容も調べる。 */
            map(EDGE, 8192);
            volatile uint64_t *words = (void *)EDGE;
            REQUIRE(!words[0] && !words[512]);
            words[0] = cpu + 1;
            words[512] = i + 1;
            REQUIRE(words[0] == cpu + 1 && words[512] == i + 1);
            unmap(EDGE, 8192);
        }
        call.message.data[0] = cpu;
        call.message.data[1] = i;
        struct pacha_delivery reply;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, load->endpoint, INPUT(call), OUTPUT(reply)) == 0);
        REQUIRE(reply.message.size == 2 && reply.message.data[0] == cpu && reply.message.data[1] == i);
    }
    REQUIRE(load->marker == cpu + 1);
    finish(0);
}

static void stress(void)
{
    unsigned cpus = cpu_count();
    REQUIRE(cpus && cpus <= MAX_WORKERS);
    struct pacha_event_create event = {.create = {NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DUP}};
    load->event = invoke(PACHA_SYS_IO, PACHA_IO_EVENT, NONE, INPUT(event), EMPTY);
    REQUIRE(load->event >= 0);
    struct pacha_pair_create create = {{{NONE, 0, PACHA_R_CALL}, cpus}, PACHA_R_RECV};
    _Alignas(8) struct pacha_pair ends;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, INPUT(create), OUTPUT(ends)) == 0);
    load->endpoint = ends.first;
    load->marker = 0;
    /* 最後のThread作成時は全員のThread FDと最後の子Task FDが共存する。
     * 受信中はその子Taskの枠を返信FDに再利用できる。 */
    reserve_fds(cpus + 1);
    for (unsigned left = STRESS_ROUNDS; left; left -= load->rounds) {
        load->rounds = left < GROUP_ROUNDS ? left : GROUP_ROUNDS;
        int threads[MAX_WORKERS];
        unsigned seen[MAX_WORKERS] = {0};
        for (unsigned i = 0; i < cpus; ++i) {
            struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN};
            int child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
            REQUIRE(child >= 0);
            threads[i] = spawn_on(child, (uintptr_t)load_worker, stack(0), i, 1u << i);
            close_fd(child);
        }
        for (unsigned i = 0; i < load->rounds * cpus; ++i) {
            struct pacha_receive receive = {64, 0, PACHA_FOREVER};
            struct pacha_delivery d;
            REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, ends.second, INPUT(receive), OUTPUT(d)) == 0);
            unsigned cpu = d.message.data[0];
            REQUIRE(d.message.size == 2 && cpu < cpus && d.message.data[1] == seen[cpu]);
            ++seen[cpu];
            REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_REPLY, d.reply, INPUT(d.message), EMPTY) == 0);
        }
        for (unsigned i = 0; i < cpus; ++i) {
            REQUIRE(seen[i] == load->rounds);
            join(threads[i], 0);
        }
        uint64_t value;
        transfer_count(load->event, PACHA_IO_READ, &value);
        REQUIRE(value == cpus * load->rounds && !load->marker);
    }
    close_fd(load->event);
    close_fd(ends.first);
    close_fd(ends.second);
}
#endif

void test_smp(void)
{
    map(SCRATCH, LENGTH);
    int a = spawn_on(SELF, (uintptr_t)spinner, stack(0), 0, 1);
    int b = spawn_on(SELF, (uintptr_t)spinner, stack(1), 1, 1);
    join(a, 0);
    join(b, 0);
    REQUIRE(shared->turn == 8 && shared->apic[0] == shared->apic[1]);
    cancellation();
    if (cpu_count() > 1) {
        shootdown();
        remote_exit();
        migrate();
        aliases();
        conversations();
    }
#ifdef STRESS_ROUNDS
    stress();
#endif
    unmap(SCRATCH, LENGTH);
}
