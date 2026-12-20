#include "test.h"

static volatile uint64_t *const target = (void *)0x1200000;
static volatile uint64_t *const source = (void *)0x1201000;

static void reader(int expected)
{
    REQUIRE(*target == (uint64_t)expected);
    finish(0);
}

static void map_page(int fd, volatile uint64_t *page, unsigned placement)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {(uintptr_t)page, 4096, 0, rw, rw, placement, fd == NONE, fd, 0};
    struct pacha_list list = {(uintptr_t)&map, 1};
    uint64_t va;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == 0);
    REQUIRE(va == map.address);
}

static _Noreturn void repair(struct pacha_signal_frame *frame)
{
    REQUIRE(!frame->signal.number && frame->vector == 14);
    REQUIRE(frame->address == (uintptr_t)target && frame->error == 4);
    /* 要求元の命令を再開した時に新しい匿名ページを参照できることを確認する。 */
    map_page(NONE, target, PACHA_REPLACE);
    struct pacha_signal_state back = {.restore = (uintptr_t)frame}, old;
    invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL_STATE, NONE, INPUT(back), OUTPUT(old));
    finish(__LINE__);
}

static _Noreturn void handled(void)
{
    struct pacha_signal_state enable = {0, (uintptr_t)repair, 0x7f4000}, old;
    REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL_STATE, NONE, INPUT(enable), OUTPUT(old)) == 0);
    REQUIRE(!*target);
    finish(0);
}

static void close_handle(int fd)
{
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY) == 0);
}

void test_pager(void)
{
    struct pacha_alloc a = {{NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_SHARE}, 4096};
    int src = invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, NONE, INPUT(a), EMPTY);
    REQUIRE(src >= 0);
    map_page(src, source, PACHA_FIXED);
    *source = 73;
    a.create.rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_PAGER;
    int mem = invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, NONE, INPUT(a), EMPTY);
    REQUIRE(mem >= 0);
    a = (struct pacha_alloc){{NONE, 0, PACHA_R_BIND | PACHA_R_RECV | PACHA_R_SUPPLY}, 1};
    int port = invoke(PACHA_SYS_PAGER, PACHA_PAGER_CREATE, NONE, INPUT(a), EMPTY);
    REQUIRE(port >= 0);
    struct pacha_attachment attach = {mem, 0, 0, 4096, 123};
    REQUIRE(invoke(PACHA_SYS_PAGER, PACHA_PAGER_ATTACH, port, INPUT(attach), EMPTY) == 0);
    map_page(mem, target, PACHA_FIXED);
    enum { FAIL, HANDLED, KILL, REPLACE, SUPPLY };
    for (int mode = FAIL; mode <= SUPPLY; ++mode) {
        uintptr_t entry = mode == HANDLED ? (uintptr_t)handled : (uintptr_t)reader;
        int th = spawn_on(SELF, entry, 0x7f8000, mode == REPLACE ? 0 : 73,
                          cpu_count() > 1 ? 2 : 1);
        struct pacha_fault fault;
        struct pacha_value deadline = {PACHA_FOREVER};
        REQUIRE(invoke(PACHA_SYS_PAGER, PACHA_PAGER_RECEIVE, port, INPUT(deadline), OUTPUT(fault)) == 0);
        REQUIRE(fault.cookie == 123 && fault.bytes == 4096 && !fault.offset);
        if (mode == SUPPLY) {
            struct pacha_supply supply = {fault.id, 0, src, 0};
            REQUIRE(invoke(PACHA_SYS_PAGER, PACHA_PAGER_SUPPLY, port, INPUT(supply), EMPTY) == 0);
            join(th, 0);
            break;
        }
        if (mode == KILL) {
            _Alignas(8) struct pacha_reason reason = {PACHA_CANCELLED, 0};
            REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_KILL, th, INPUT(reason), EMPTY) == 0);
            join(th, PACHA_CANCELLED);
        }
        if (mode == REPLACE) {
            /* 旧要求に答える前に、差し替えた匿名ページだけで再開できること。 */
            map_page(NONE, target, PACHA_REPLACE);
            join(th, 0);
            map_page(mem, target, PACHA_REPLACE);
        }
        struct pacha_failure failure = {fault.id, PACHA_IO_ERROR, 0};
        REQUIRE(invoke(PACHA_SYS_PAGER, PACHA_PAGER_FAIL, port, INPUT(failure), EMPTY) == 0);
        if (mode == FAIL)
            join(th, PACHA_FAULT);
        if (mode == HANDLED) {
            join(th, 0);
            map_page(mem, target, PACHA_REPLACE);
        }
    }
    struct pacha_range range = {(uintptr_t)target, 8192};
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(range), EMPTY) == 0);
    close_handle(port);
    close_handle(mem);
    close_handle(src);
}
