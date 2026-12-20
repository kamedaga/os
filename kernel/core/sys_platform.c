#include "entry_internal.h"
#include "parallel.h"

/* 可変長出力は入口で書込み可能な全ページを固定済み。固定先への直接転送に
 * 統一し、断片化した環境でも最大64 KiBの連続した一時領域を要求しない。 */
static int64_t system_transfer(struct sys_context *c)
{
    if (!c->runtime->platform)
        return IO;
    bool input = c->regs.rdi == PACHA_SYSTEM_LOG_WRITE;
    struct user_span *s = &c->output;
    if (input) {
        struct pacha_range r = c->in.range;
        if (!r.bytes || r.bytes > PACHA_IO_BYTES)
            return r.bytes ? LIMIT : INVALID;
        if (c->local && !space_local(sys_space(c), r.address, r.bytes, false))
            return SYS_RELOCK;
        /* log.writeに出力は無い。入口のreleaseで同じ記録から読取り固定も返す。 */
        int error = user_pin(sys_space(c), r.address, r.bytes, false, s);
        if (error)
            return error;
    }
    struct io_vec vec[COPY_PAGES];
    size_t left = s->size, offset = s->offset;
    for (unsigned i = 0; i < s->count; ++i) {
        const struct page_pin *pin = &s->pins[i];
        if (!input && !pin->write)
            __builtin_trap();
        unsigned char *page = frame_data(pin->frame->pool, pin->frame);
        size_t n = left < PAGE_SIZE - offset ? left : PAGE_SIZE - offset;
        vec[i] = (struct io_vec){page + offset, n};
        left -= n;
        offset = 0;
    }
    c->written = 0;
    c->vectors = vec;
    c->vector_count = s->count;
    /* 乱数源とログはFD表から独立している。固定数に触れる前に排他を戻す。 */
    struct task *t = c->thread->task;
    if (c->local)
        guard_drop(&c->access);
    int64_t result = c->runtime->platform(c);
    if (c->local)
        guard_take(&c->access, &t->access, LOCK_FD, (uintptr_t)t);
    c->vectors = NULL;
    c->vector_count = 0;
    return result >= 0 && (uint64_t)result > s->size ? IO : result;
}

int64_t sys_machine(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_DEVICE)
        return sys_device(c);
    if (c->regs.rax == PACHA_SYS_SYSTEM) {
        if (c->regs.rdi != PACHA_SYSTEM_SHUTDOWN)
            return system_transfer(c);
        if (c->in.value.value > 1)
            return INVALID;
    }
    return c->runtime->platform ? c->runtime->platform(c) : IO;
}
