#include "test.h"

/* SYSCALLで破壊されるRCXとR11を明示する。テストではR12とXMM15にも
 * 各スタック固有の値を置き、待機を挟む呼出しから戻るたびに照合する。 */
int64_t invoke(uint64_t group, uint64_t op, int64_t fd, const void *input,
                      uint64_t bytes, void *output, uint64_t capacity)
{
    register uint64_t r10 __asm__("r10") = bytes;
    register void *r8 __asm__("r8") = output;
    register uint64_t r9 __asm__("r9") = capacity;
    uint64_t cookie = (uintptr_t)&capacity, saved, simd;
    __asm__ volatile("mov %[cookie], %%r12; movq %%r12, %%xmm15; syscall;"
                     "mov %%r12, %[saved]; movq %%xmm15, %[simd]"
                     : "+a"(group), [saved]"=r"(saved), [simd]"=r"(simd)
                     : "D"(op), "S"(fd), "d"(input), "r"(r10), "r"(r8), "r"(r9),
                       [cookie]"r"(cookie)
                     : "rcx", "r11", "r12", "xmm15", "cc", "memory");
    if (saved != cookie || simd != cookie)
        __builtin_trap();
    return group;
}

_Noreturn void finish(int result)
{
    _Alignas(8) struct pacha_reason reason = {result, 0};
    invoke(PACHA_SYS_THREAD, PACHA_THREAD_EXIT, NONE, INPUT(reason), EMPTY);
    __builtin_trap();
}

void tls(uint64_t *values)
{
    struct pacha_tls bases = {(uintptr_t)values, (uintptr_t)(values + 1)};
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_TLS, NONE, INPUT(bases), EMPTY) == 0);
}

void verify(uint64_t first, uint64_t second)
{
    uint16_t cs;
    uint64_t fs, gs;
    __asm__ volatile("mov %%cs,%0; mov %%fs:0,%1; mov %%gs:0,%2"
                     : "=r"(cs), "=r"(fs), "=r"(gs) : : "memory");
    REQUIRE((cs & 3) == 3 && fs == first && gs == second);
}

static volatile uint64_t *const shared_address = (void *)0x1000000;

static _Noreturn void server(int endpoint)
{
    uint64_t values[] = {31, 41};
    tls(values);
    REQUIRE(*shared_address == 123);
    *shared_address = 456;
    for (unsigned i = 0; i < 8; ++i) {
        struct pacha_receive receive = {64, 0, PACHA_FOREVER};
        struct pacha_delivery d;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, endpoint, INPUT(receive), OUTPUT(d)) == 0);
        REQUIRE(d.reply >= 0 && d.message.size == 1 && d.message.data[0] == i);
        verify(31, 41);
        REQUIRE(*shared_address == 456);
        d.message.data[0] += 42;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_REPLY, d.reply, INPUT(d.message), EMPTY) == 0);
    }
    finish(0);
}

static _Noreturn void blocked(int endpoint)
{
    struct pacha_call call = {.receive = {64, 0, PACHA_FOREVER}};
    invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call),
           (void *)shared_address, sizeof(struct pacha_delivery));
    finish(98);
}

static _Noreturn void bad_write(void)
{
    *shared_address = 777;
    finish(99);
}

unsigned cpu_count(void)
{
    struct pacha_system_info info;
    REQUIRE(invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, NONE, EMPTY, OUTPUT(info)) == 0);
    REQUIRE(info.cpus && info.cpus <= 64 * PACHA_BATCH);
    return info.cpus;
}

int spawn_on(int task, uintptr_t entry, uintptr_t top, int arg, uint64_t mask)
{
    uint64_t affinity[PACHA_BATCH] = {mask};
    struct pacha_new_thread a = {
        {NONE, 0, PACHA_R_START | PACHA_R_CONTEXT | PACHA_R_INSPECT | PACHA_R_CONTROL |
                  PACHA_R_SCHEDULE | PACHA_R_WAIT | PACHA_R_SIGNAL},
        entry, top - 8, {(uintptr_t)affinity, (cpu_count() + 63) / 64}
    };
    int fd = invoke(PACHA_SYS_THREAD, PACHA_THREAD_CREATE, task, INPUT(a), EMPTY);
    REQUIRE(fd >= 0);
    struct pacha_context_io io = {.write = 1, .context = {
        .rip = entry, .rsp = a.stack, .rflags = 0x3202, .rdi = arg}};
    struct pacha_context out;
    /* IOPLを指定した復帰文脈は公開できない。 */
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, fd, INPUT(io), OUTPUT(out)) == PACHA_INVALID);
    io.context.rflags = 0x202;
    io.context.rip = UINT64_MAX;
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, fd, INPUT(io), OUTPUT(out)) == PACHA_INVALID);
    io.context.rip = entry;
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, fd, INPUT(io), OUTPUT(out)) == 0);
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_START, fd, EMPTY, EMPTY) == 0);
    return fd;
}

void join(int thread, int expected)
{
    _Alignas(8) struct pacha_reason reason;
    _Alignas(8) struct pacha_watch watch = {thread, PACHA_EXITED};
    struct pacha_once once = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
    REQUIRE(invoke(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, NONE, INPUT(once), EMPTY) == 1);
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_RESULT, thread, EMPTY, OUTPUT(reason)) == 0);
    REQUIRE(reason.reason == expected);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, thread, EMPTY, EMPTY) == 0);
}

static void test_zero_page(void)
{
    struct pacha_mapping map = {
        .bytes = 4096, .protection = PACHA_VM_READ | PACHA_VM_WRITE,
        .ceiling = PACHA_VM_READ | PACHA_VM_WRITE | PACHA_VM_EXEC,
        .placement = PACHA_FIXED, .private_copy = 1, .source = NONE
    };
    struct pacha_list list = {(uintptr_t)&map, 1};
    uint64_t va = UINT64_MAX;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == 0);
    REQUIRE(va == 0);
    /* CのNULL参照を避け、実際に先頭バイトへretを書いてRXに切り替える。 */
    __asm__ volatile("movb $0xc3, (%0)" : : "r"(va) : "memory");
    struct pacha_protect rx = {{0, 4096}, PACHA_VM_READ | PACHA_VM_EXEC, 0};
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_PROTECT, SELF, INPUT(rx), EMPTY) == 0);
    __asm__ volatile("call *%0" : : "r"(va) : "memory");
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(rx.range), EMPTY) == 0);
}

__attribute__((section(".initial"))) _Noreturn void _start(void)
{
    uint64_t values[] = {11, 21};
    tls(values);
    test_zero_page();
    struct pacha_mapping map = {
        (uintptr_t)shared_address, 4096, 0, PACHA_VM_READ | PACHA_VM_WRITE,
        PACHA_VM_READ | PACHA_VM_WRITE, PACHA_FIXED, 1, NONE, 0
    };
    struct pacha_list list = {(uintptr_t)&map, 1};
    uint64_t va;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == 0);
    REQUIRE(va == map.address && !*shared_address);
    *shared_address = 123;
    struct pacha_pair_create create = {{{NONE, 0, PACHA_R_CALL}, 2}, PACHA_R_RECV};
    _Alignas(8) struct pacha_pair pair;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, INPUT(create), OUTPUT(pair)) == 0);
    struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN};
    int child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
    REQUIRE(child >= 0);
    int worker = spawn_on(child, (uintptr_t)server, 0x7f8000, pair.second, 1);
    for (unsigned i = 0; i < 8; ++i) {
        struct pacha_call call = {.message = {.data = {i}, .size = 1}, .receive = {64, 0, PACHA_FOREVER}};
        struct pacha_delivery d;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, pair.first, INPUT(call), OUTPUT(d)) == 0);
        REQUIRE(d.message.size == 1 && d.message.data[0] == i + 42);
        verify(11, 21);
        REQUIRE(*shared_address == 123);
    }
    join(worker, 0);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, child, EMPTY, EMPTY) == 0);
    struct pacha_protect protect = {{va, 4096}, PACHA_VM_READ, 0};
    /* 要求の配送時点で返信先は固定済み。別CPUで退避途中でも解除は失敗する。 */
    int waiter = spawn_on(SELF, (uintptr_t)blocked, 0x7f8000, pair.first, 1);
    struct pacha_receive receive = {64, 0, PACHA_FOREVER};
    struct pacha_delivery pending;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, INPUT(receive), OUTPUT(pending)) == 0);
    REQUIRE(pending.reply >= 0);
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(protect.range), EMPTY) == PACHA_BUSY);
    _Alignas(8) struct pacha_reason cancel = {PACHA_CANCELLED, 0};
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_KILL, waiter, INPUT(cancel), EMPTY) == 0);
    join(waiter, PACHA_CANCELLED);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, pending.reply, EMPTY, EMPTY) == 0);
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_PROTECT, SELF, INPUT(protect), EMPTY) == 0);
    /* 未処理の同期例外はTaskごと終了する。監視者は別の空間に残す。 */
    child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
    REQUIRE(child >= 0);
    join(spawn_on(child, (uintptr_t)bad_write, 0x7f8000, 0, 1), PACHA_FAULT);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, child, EMPTY, EMPTY) == 0);
    REQUIRE(*shared_address == 123);
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(protect.range), EMPTY) == 0);
    struct pacha_value clock = {PACHA_MONOTONIC};
    struct pacha_time time;
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, INPUT(clock), OUTPUT(time)) == 0);
    struct pacha_value deadline = {time.ns + 1000000};
    REQUIRE(invoke(PACHA_SYS_WAIT, PACHA_WAIT_SLEEP, NONE, INPUT(deadline), EMPTY) == 0);
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, INPUT(clock), OUTPUT(time)) == 0);
    REQUIRE(time.ns >= deadline.value);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, pair.first, EMPTY, EMPTY) == 0);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, pair.second, EMPTY, EMPTY) == 0);
    test_pager();
    test_runtime();
    test_smp();
    test_devices();
    verify(11, 21);
    test_exec();
}
