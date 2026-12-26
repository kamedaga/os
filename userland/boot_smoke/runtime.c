#include "test.h"

static volatile uint64_t *const received = (void *)0x7f1000;

static int configure(struct pacha_signal_state value)
{
    struct pacha_signal_state old;
    return invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL_STATE, NONE, INPUT(value), OUTPUT(old));
}

static _Noreturn void handler(struct pacha_signal_frame *f)
{
    struct pacha_signal_state back = {.restore = (uintptr_t)f};
    REQUIRE((uintptr_t)f >= 0x7f3000 && (uintptr_t)f < 0x7f4000);
    if (f->signal.number) {
        REQUIRE(f->signal.number == 2 || f->signal.number == 64);
        *received = f->signal.value;
    } else {
        REQUIRE(f->vector == 6);
        f->context.rip += 2;
        *received = 99;
    }
    /* 破損した復帰要求でフレームを消費しない。正しい値に戻して再試行する。 */
    ++f->generation;
    REQUIRE(configure(back) == PACHA_FAULT);
    --f->generation;
    f->context.rflags |= 0x3000;
    REQUIRE(configure(back) == PACHA_FAULT);
    f->context.rflags &= ~UINT64_C(0x3000);
    uint64_t gs = f->context.gs;
    f->context.gs = UINT64_C(1) << 47;
    REQUIRE(configure(back) == PACHA_FAULT);
    f->context.gs = gs;
    configure(back);
    finish(__LINE__);
}

static _Noreturn void waiting(void)
{
    struct pacha_signal_state enable = {0, (uintptr_t)handler, 0x7f4000};
    REQUIRE(configure(enable) == 0);
    *received = 1;
    struct pacha_value deadline = {PACHA_FOREVER};
    if (*received == 1) {
        /* 送信と待機の間に割込みが入っても、有限期限で再検査する。 */
        struct pacha_value id = {PACHA_MONOTONIC};
        struct pacha_time t;
        REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, INPUT(id), OUTPUT(t)) == 0);
        deadline.value = t.ns + 50000000;
        int rc = invoke(PACHA_SYS_WAIT, PACHA_WAIT_SLEEP, NONE, INPUT(deadline), EMPTY);
        REQUIRE(rc == 0 || rc == PACHA_CANCELLED);
    }
    REQUIRE(*received == 81);
    finish(0);
}

static _Noreturn void call_with_signal(int endpoint, int defer)
{
    if (defer) {
        struct pacha_value policy = {PACHA_DEFER_IPC};
        REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL_DEFER, NONE, INPUT(policy), EMPTY) == 0);
        policy.value = UINT64_MAX;
        REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL_DEFER, NONE, INPUT(policy), EMPTY) == PACHA_INVALID);
    }
    struct pacha_signal_state enable = {0, (uintptr_t)handler, 0x7f4000};
    REQUIRE(configure(enable) == 0);
    struct pacha_call call = {.receive = {64, 0, PACHA_FOREVER}};
    struct pacha_delivery reply;
    int rc = invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, endpoint, INPUT(call), OUTPUT(reply));
    if (defer)
        REQUIRE(!rc && reply.message.size == 1 && reply.message.data[0] == 42);
    else
        REQUIRE(rc == PACHA_CANCELLED);
    REQUIRE(*received == 82);
    finish(0);
}

static _Noreturn void caller(int endpoint) { call_with_signal(endpoint, 0); }
static _Noreturn void deferred_caller(int endpoint) { call_with_signal(endpoint, 1); }

static void stopped_signal(int defer)
{
    struct pacha_pair_create create = {{{NONE, 0, PACHA_R_CALL}, 1}, PACHA_R_RECV};
    _Alignas(8) struct pacha_pair pair;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, INPUT(create), OUTPUT(pair)) == 0);
    struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN | PACHA_R_CONTROL | PACHA_R_SIGNAL};
    int child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
    REQUIRE(child >= 0);
    uintptr_t entry = (uintptr_t)(defer ? deferred_caller : caller);
    int th = spawn_on(child, entry, 0x7f8000, pair.first, cpu_count() > 1 ? 2 : 1);
    /* 返信権を受け取った時点で子の無期限待機は登録済み。時間差に依存させない。 */
    struct pacha_receive receive = {64, 0, PACHA_FOREVER};
    struct pacha_delivery d;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, pair.second, INPUT(receive), OUTPUT(d)) == 0);
    struct pacha_control action = {PACHA_STOP, 0};
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_CONTROL, child, INPUT(action), EMPTY) == 0);
    struct pacha_signal sig = {2, 82};
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_SIGNAL, child, INPUT(sig), EMPTY) == 0);
    action.action = PACHA_RESUME;
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_CONTROL, child, INPUT(action), EMPTY) == 0);
    if (defer) {
        d.message.size = 1;
        d.message.data[0] = 42;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_REPLY, d.reply, INPUT(d.message), EMPTY) == 0);
    } else {
        REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, d.reply, EMPTY, EMPTY) == 0);
    }
    join(th, 0);
    int fds[] = {child, pair.first, pair.second};
    for (unsigned i = 0; i < sizeof fds / sizeof fds[0]; ++i)
        REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fds[i], EMPTY, EMPTY) == 0);
}

static unsigned leaf7_ebx(void)
{
    unsigned a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
    if (a < 7) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    return b;
}

static void test_signal_bases(void)
{
    if (!(leaf7_ebx() & 1)) return;

    /* 上位の基底は参照せず、例外配送と復帰をまたいで値だけを照合する。 */
    uint64_t fs, gs, saved_fs, saved_gs;
    const uint64_t high = UINT64_C(0xffff800000000000);
    __asm__ volatile("rdfsbase %0; rdgsbase %1" : "=r"(saved_fs), "=r"(saved_gs));
    __asm__ volatile("wrfsbase %0; wrgsbase %1" : : "r"(high), "r"(UINT64_MAX) : "memory");
    *received = 0;
    __asm__ volatile("ud2" ::: "memory");
    __asm__ volatile("rdfsbase %0; rdgsbase %1" : "=r"(fs), "=r"(gs));
    __asm__ volatile("wrfsbase %0; wrgsbase %1" : : "r"(saved_fs), "r"(saved_gs) : "memory");
    REQUIRE(*received == 99 && fs == high && gs == UINT64_MAX);
}

static void signals(void)
{
    struct pacha_signal_state enable = {2, (uintptr_t)handler, 0x7f4000};
    REQUIRE(configure(enable) == 0);
    *received = 0;
    struct pacha_signal sig = {2, 42};
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_SIGNAL, SELF, INPUT(sig), EMPTY) == 0);
    REQUIRE(!*received);
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_SIGNAL, SELF, INPUT(sig), EMPTY) == PACHA_LIMIT);
    /* マスク中の番号2を保存したまま、別番号を先に配送できる。 */
    sig.value = 0;
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_SIGNAL, SELF, INPUT(sig), EMPTY) == PACHA_LIMIT);
    sig = (struct pacha_signal){64, 64};
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_SIGNAL, SELF, INPUT(sig), EMPTY) == 0);
    REQUIRE(*received == 64);
    enable.mask = 0;
    REQUIRE(configure(enable) == 0 && *received == 42);
    __asm__ volatile("ud2" ::: "memory");
    REQUIRE(*received == 99);
    test_signal_bases();
    REQUIRE(configure((struct pacha_signal_state){0}) == 0);
    *received = 0;
    int th = spawn_on(SELF, (uintptr_t)waiting, 0x7f8000, 0, cpu_count() > 1 ? 2 : 1);
    while (!*received)
        invoke(PACHA_SYS_THREAD, PACHA_THREAD_YIELD, NONE, EMPTY, EMPTY);
    sig = (struct pacha_signal){2, 81};
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL, th, INPUT(sig), EMPTY) == 0);
    join(th, 0);
}

static void services(void)
{
    struct pacha_value clock = {PACHA_REALTIME};
    struct pacha_time t;
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, INPUT(clock), OUTPUT(t)) == 0);
    REQUIRE(t.ns > UINT64_C(946684800000000000));
    int fd = invoke(PACHA_SYS_TIME, PACHA_TIME_PAGE, NONE, EMPTY, EMPTY);
    REQUIRE(fd >= 0);
    struct pacha_mapping m = {0x1100000, 4096, 0, 3, 3, PACHA_FIXED, 0, fd, 0};
    struct pacha_list list = {(uintptr_t)&m, 1};
    uint64_t address;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(address)) == PACHA_DENIED);
    m.protection = m.ceiling = PACHA_VM_READ;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(address)) == 0);
    const struct pacha_clock_page *page = (void *)address;
    REQUIRE(page->ticks_per_ms && page->epoch_ns && page->epoch_ns <= t.ns);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY) == 0);
    struct pacha_alloc timer = {{NONE, 0, PACHA_R_CONFIG | PACHA_R_INSPECT}, PACHA_REALTIME};
    fd = invoke(PACHA_SYS_TIME, PACHA_TIME_TIMER, NONE, INPUT(timer), EMPTY);
    REQUIRE(fd >= 0);
    struct pacha_timer set = {t.ns + 10000000000, 0}, old;
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_ARM, fd, INPUT(set), OUTPUT(old)) == 0);
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_QUERY, fd, EMPTY, OUTPUT(old)) == 0 && old.first == set.first);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY) == 0);
    /* 先頭と末尾が非整列の状態でページをまたぐ。失敗時は全域が元のまま。 */
    unsigned char random[4101] = {1};
    random[4100] = 2;
    struct pacha_value bytes = {sizeof random - 2};
    int n = invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_RANDOM, NONE, INPUT(bytes), random + 1, bytes.value);
    unsigned a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    unsigned supported = (c & (1u << 30)) | (leaf7_ebx() & (1u << 18));
    REQUIRE(random[0] == 1 && random[4100] == 2);
    REQUIRE(supported ? n == (int)bytes.value : n == PACHA_AGAIN);
    unsigned changed = 0;
    for (unsigned i = 1; i <= bytes.value; ++i)
        changed |= random[i];
    REQUIRE(!!changed == !!supported);
    struct { struct pacha_log_header header; char text[128]; } out;
    struct pacha_log_read read = {0, sizeof out};
    /* 行の途中で読取りが切れても、起動記録にUARTの色指定やCRを含めない。 */
    static const char banner[] = "[00000.000] Welcome to the PachaOS Microkernel!\n";
    unsigned lines = 0;
    for (;;) {
        n = invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_LOG_READ, 2, INPUT(read), OUTPUT(out));
        if (n == PACHA_AGAIN)
            break;
        REQUIRE(n > (int)sizeof out.header && n <= (int)sizeof out);
        unsigned bytes_read = n - sizeof out.header;
        REQUIRE(!out.header.lost && out.header.next == read.cursor + bytes_read);
        for (unsigned i = 0; i < bytes_read; ++i) {
            if (read.cursor + i < sizeof banner - 1)
                REQUIRE(out.text[i] == banner[read.cursor + i]);
            REQUIRE(out.text[i] != '\033' && out.text[i] != '\r');
            lines += out.text[i] == '\n';
        }
        read.cursor = out.header.next;
    }
    REQUIRE(lines >= 2 && read.cursor > sizeof out.text);
    static const char message[] = "Runtime ready\n";
    struct pacha_range text = {(uintptr_t)message, sizeof message - 1};
    REQUIRE(invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_LOG_WRITE, 2, INPUT(text), EMPTY) == (int)text.bytes);
    REQUIRE(invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_LOG_READ, 2, INPUT(read), OUTPUT(out)) ==
            (int)(sizeof out.header + text.bytes));
    REQUIRE(out.header.next == read.cursor + text.bytes && !out.header.lost);
    for (unsigned i = 0; i < text.bytes; ++i)
        REQUIRE(out.text[i] == message[i]);
    read.cursor = out.header.next;
    REQUIRE(invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_LOG_READ, 2, INPUT(read), OUTPUT(out)) == PACHA_AGAIN);
    struct pacha_value power = {2};
    REQUIRE(invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_SHUTDOWN, 3, INPUT(power), EMPTY) == PACHA_INVALID);
    REQUIRE(invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_SHUTDOWN, 2, INPUT(power), EMPTY) == PACHA_BAD_FD);
}

static void keyboard(void)
{
    struct pacha_cursor cursor = {PACHA_I8042, 0};
    struct pacha_resource r;
    int rc = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_LIST, 1, INPUT(cursor), OUTPUT(r));
    if (rc == PACHA_AGAIN)
        return;
    REQUIRE(rc == 0 && r.kind == PACHA_I8042);
    struct pacha_alloc claim = {{NONE, 0, PACHA_R_CONFIG}, r.id};
    int fd = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_CLAIM, 1, INPUT(claim), EMPTY);
    REQUIRE(fd >= 0);
    struct pacha_access access = {.offset = 0x64, .width = 1};
    struct pacha_value status;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(access), OUTPUT(status)) == 0);
    access.write = 1;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(access), OUTPUT(status)) == PACHA_DENIED);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY) == 0);
}

void test_runtime(void)
{
    signals();
    stopped_signal(0);
    stopped_signal(1);
    services();
    keyboard();
#ifdef POWER_TEST
    struct pacha_value action = {POWER_TEST};
    invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_SHUTDOWN, 3, INPUT(action), EMPTY);
    finish(__LINE__);
#endif
}

static _Noreturn void sibling(void)
{
    __atomic_store_n(received, 1, __ATOMIC_RELEASE);
    for (;;)
        __asm__ volatile("pause");
}

static _Noreturn void replaced(uint64_t task, uint64_t thread, int worker, int image)
{
    struct pacha_ids ids;
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_SELF, NONE, EMPTY, OUTPUT(ids)) == 0);
    REQUIRE(ids.task == task && ids.thread == thread);
    struct pacha_fd_info info;
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, image, EMPTY, OUTPUT(info)) == PACHA_BAD_FD);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, 2, EMPTY, OUTPUT(info)) == PACHA_BAD_FD);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, 3, EMPTY, OUTPUT(info)) == 0);
    REQUIRE(*received == 0);
    join(worker, PACHA_CANCELLED);
    finish(0);
}

_Noreturn void test_exec(void)
{
    extern const unsigned char image_end[];
    uint64_t bytes = ((uintptr_t)image_end - 0x400000 + 4095) & ~UINT64_C(4095);
    struct pacha_new_task task = {{NONE, 0, PACHA_R_CONTROL | PACHA_R_MAP}, -1, 0, {0, 0}};
    int image = invoke(PACHA_SYS_TASK, PACHA_TASK_CREATE, SELF, INPUT(task), EMPTY);
    REQUIRE(image >= 0);
    struct pacha_alloc a = {{NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC}, bytes};
    int source = invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, NONE, INPUT(a), EMPTY);
    REQUIRE(source >= 0);
    struct pacha_mapping maps[] = {
        {0x1800000, bytes, 0, 3, 3, PACHA_FIXED, 0, source, 0},
        {0x7f0000, 65536, 0, 3, 3, PACHA_FIXED, 1, NONE, 0},
    };
    struct pacha_list list = {(uintptr_t)maps, 1};
    uint64_t addresses[2];
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(addresses)) == 0);
    volatile unsigned char *dest = (void *)addresses[0];
    for (unsigned i = 0; i < bytes; ++i)
        dest[i] = ((const unsigned char *)0x400000)[i];
    maps[0].address = 0x400000;
    maps[0].protection = maps[0].ceiling = PACHA_VM_READ | PACHA_VM_EXEC;
    list.count = 2;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, image, INPUT(list), OUTPUT(addresses)) == 0);
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, source, EMPTY, EMPTY) == 0);
    _Alignas(8) struct pacha_flag_change flag = {PACHA_CLOEXEC, PACHA_CLOEXEC};
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_FLAGS, 2, INPUT(flag), EMPTY) == 0);
    struct pacha_ids ids;
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_SELF, NONE, EMPTY, OUTPUT(ids)) == 0);
    *received = 0;
    int worker = spawn_on(SELF, (uintptr_t)sibling, 0x7f8000, 0, cpu_count() > 1 ? 2 : 1);
    while (!__atomic_load_n(received, __ATOMIC_ACQUIRE))
        invoke(PACHA_SYS_THREAD, PACHA_THREAD_YIELD, NONE, EMPTY, EMPTY);
    struct pacha_replace replace = {.image = image, .context = {
        .rip = (uintptr_t)replaced, .rsp = 0x800000 - 8, .rflags = 0x3202,
        .rdi = ids.task, .rsi = ids.thread, .rdx = worker, .rcx = image}};
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_REPLACE, SELF, INPUT(replace), EMPTY) == PACHA_INVALID);
    REQUIRE(*received == 1);
    replace.context.rflags = 0x202;
    invoke(PACHA_SYS_TASK, PACHA_TASK_REPLACE, SELF, INPUT(replace), EMPTY);
    finish(__LINE__);
}
