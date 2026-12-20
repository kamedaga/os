#include "local.h"
#include "vm_internal.h"

extern int platform_power(unsigned);
static struct object log_object, power_object;

static uint8_t cmos(uint8_t reg)
{
    uint8_t value;
    __asm__ volatile("outb %0, $0x70; inb $0x71, %0" : "=a"(value) : "0"(reg));
    return value;
}

static uint64_t rtc_seconds(void)
{
    /* 起動時にBSPだけがCMOSを読む。秒の繰上がりで日付が混ざる場合は取り直す。 */
    for (unsigned i = 0; i < 10000; ++i) {
        if (cmos(10) & 128)
            continue;
        uint8_t mode = cmos(11);
        uint8_t v[] = {cmos(0), cmos(2), cmos(4), cmos(7), cmos(8), cmos(9)};
        if ((cmos(10) & 128) || v[0] != cmos(0))
            continue;
        return rtc_timestamp(mode, v);
    }
    return 0;
}

void install_system(struct fd_table *files)
{
    uint64_t utc = rtc_seconds() * UINT64_C(1000000000);
    uint64_t elapsed = now();
    if (utc > elapsed)
        boot_runtime()->epoch_ns = utc - elapsed;
    object_init(&log_object, OBJ_LOG, boot_factory());
    object_init(&power_object, OBJ_POWER, boot_factory());
    struct capability log = {&log_object, R_READ | R_WRITE | R_DUP | R_TRANSFER | R_INSPECT | R_FLAGS};
    struct capability power = {&power_object, R_CONTROL | R_TRANSFER | R_INSPECT | R_FLAGS};
    check(fd_install(files, 2, &log, 0));
    check(fd_install(files, 3, &power, NO_INHERIT));
}

static int64_t clock_page(struct sys_context *c)
{
    /* 換算係数は起動中不変。公開前に通常のMemoryへ書き込み、読取権だけを渡す。 */
    struct pacha_clock_page page = {.epoch_ns = c->runtime->epoch_ns};
    clock_parameters(&page.origin, &page.ticks_per_ms);
    uint32_t fd;
    int error = fd_find(sys_files(c), 0, &fd);
    if (error)
        return error;
    struct sys_node *n = sys_new(c->runtime, OBJ_MEMORY);
    if (!n)
        return NO_MEMORY;
    error = memory_create(&n->memory, c->runtime->vm, c->thread->task->object.owner, PAGE_SIZE);
    if (error) {
        sys_free(c->runtime, n);
        return error;
    }
    n->memory.object.flags = SYS_MANAGED;
    struct memory_record *record;
    uint64_t request;
    error = memory_fault(&n->memory, 0, &record, &request);
    if (!error) {
        page_copy(frame_data(sys_ram(c), record->page), &page, sizeof page);
        struct capability cap = {&n->memory.object, R_READ | R_DUP | R_TRANSFER | R_INSPECT};
        error = fd_install(sys_files(c), fd, &cap, 0);
    }
    if (error)
        sys_put(c->runtime, &n->memory.object);
    return error ? (int64_t)error : fd;
}

extern bool random_fill(const struct io_vec *, unsigned count);

int64_t system_call(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_TIME) {
        if (c->regs.rdi == PACHA_TIME_PAGE)
            return clock_page(c);
        if (!c->runtime->epoch_ns)
            return IO;
        if (c->now > UINT64_MAX - c->runtime->epoch_ns)
            return LIMIT;
        c->out.time = (struct pacha_time){c->now + c->runtime->epoch_ns, 1};
        return OK;
    }
    if (c->regs.rax == PACHA_SYS_IO)
        return c->regs.rdi == PACHA_IO_WRITE ? log_transfer(c, true) : INVALID;
    switch (c->regs.rdi) {
    case PACHA_SYSTEM_RANDOM:
        return random_fill(c->vectors, c->vector_count) ? (int64_t)c->output.size : AGAIN;
    case PACHA_SYSTEM_LOG_READ: return log_transfer(c, false);
    case PACHA_SYSTEM_LOG_WRITE: return log_transfer(c, true);
    case PACHA_SYSTEM_SHUTDOWN: return platform_power(c->in.value.value);
    default: return INVALID;
    }
}
