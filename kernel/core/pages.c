#include "pages.h"

/*@ requires \valid((char *)address + (0 .. bytes - 1));
    assigns ((char *)address)[0 .. bytes - 1];
    ensures \forall integer j; 0 <= j < bytes ==> ((char *)address)[j] == 0;
*/
void page_zero(void *address, size_t bytes)
{
#if defined(__x86_64__) && !defined(__FRAMAC__)
    /* ページ初期化中もSIMD状態を使わない。領域の検証は呼出側で完了済み。 */
    __asm__ volatile("rep stosb" : "+D"(address), "+c"(bytes) : "a"(0) : "memory");
#else
    char *p = address;
    /*@ loop invariant 0 <= i <= bytes;
        loop invariant \forall integer j; 0 <= j < i ==> p[j] == 0;
        loop assigns i, p[0 .. bytes - 1];
        loop variant bytes - i;
    */
    for (size_t i = 0; i < bytes; ++i)
        p[i] = 0;
#endif
}

/*@ requires \valid((char *)dest + (0 .. bytes - 1));
    requires \valid_read((const char *)src + (0 .. bytes - 1));
    requires \separated((char *)dest + (0 .. bytes - 1),
                        (const char *)src + (0 .. bytes - 1));
    assigns ((char *)dest)[0 .. bytes - 1];
    ensures \forall integer j; 0 <= j < bytes ==>
        ((char *)dest)[j] == \old(((const char *)src)[j]);
*/
void page_copy(void *dest, const void *src, size_t bytes)
{
#if defined(__x86_64__) && !defined(__FRAMAC__)
    __asm__ volatile("rep movsb" : "+D"(dest), "+S"(src), "+c"(bytes) : : "memory");
#else
    char *d = dest;
    const char *s = src;
    /*@ loop invariant 0 <= i <= bytes;
        loop invariant \forall integer j; 0 <= j < i ==> d[j] == s[j];
        loop assigns i, d[0 .. bytes - 1];
        loop variant bytes - i;
    */
    for (size_t i = 0; i < bytes; ++i)
        d[i] = s[i];
#endif
}

void memory_refund(struct charge *c)
{
    struct factory *last = NULL;
    if (charge_release(c, true, &last))
        __builtin_trap();
    while (last) {
        struct factory *parent = NULL;
        if (factory_reap(last, &parent) != OK)
            __builtin_trap();
        last = parent;
    }
}

static int allocate(struct buddy *b, struct factory *owner, unsigned order,
                    bool user, struct frame **out)
{
    size_t bytes = (size_t)PAGE_SIZE << order;
    struct budget amount = user ? (struct budget){0, 1} : (struct budget){bytes, 0};
    struct charge pending = {0};
    int error = charge_reserve(owner, amount, &pending);
    if (error)
        return error;
    struct frame *f;
    error = buddy_take(b, order, false, &f);
    if (error) {
        memory_refund(&pending);
        return error;
    }
    /* 公開前に前の所有者の内容を消す。ページ表の未使用エントリも必ず0になる。 */
    page_zero(frame_data(b, f), bytes);
    error = generation_next(&f->generation);
    if (!error)
        error = charge_publish(&pending, &f->charge);
    if (error) {
        buddy_return(b, f, order);
        memory_refund(&pending);
        return error;
    }
    f->state = user ? USER_PAGE : KERNEL_BLOCK;
    f->refs = user ? 1 : 0;
    *out = f;
    return OK;
}

int kernel_alloc(struct buddy *b, struct factory *owner, size_t bytes, void **out)
{
    if (!bytes)
        return INVALID;
    unsigned order = 0;
    while (order < BUDDY_ORDERS && ((size_t)PAGE_SIZE << order) < bytes)
        ++order;
    if (order == BUDDY_ORDERS)
        return LIMIT;
    struct frame *f;
    int error = allocate(b, owner, order, false, &f);
    if (!error)
        *out = frame_data(b, f);
    return error;
}

static void release(struct buddy *b, struct frame *f)
{
    memory_refund(&f->charge);
    f->state = RAW_BLOCK;
    if (buddy_return(b, f, f->order) != OK)
        __builtin_trap();
}

void kernel_free(struct buddy *b, void *address)
{
    struct frame *f = frame_at(b, address);
    if (!f || f->state != KERNEL_BLOCK || frame_data(b, f) != address)
        __builtin_trap();
    release(b, f);
}

int page_new(struct buddy *b, struct factory *owner, struct frame **out)
{
    return allocate(b, owner, 0, true, out);
}

/*@ requires f == \null || \valid_read(f);
    assigns \nothing;
    ensures \result != 0 <==>
      (f != \null && (f->readers != 0 || f->writers != 0));
*/
bool page_pinned(const struct frame *f)
{
    return f && (f->readers || f->writers);
}

/* DMAは物理ページを借用し、user copyとfutexはCPU番地の存続も要求する。
 * 読取りと書込みを合算しても、個別の32ビット上限で桁あふれさせない。 */
/*@ requires f == \null || \valid_read(f);
    assigns \nothing;
    ensures \result != 0 <==>
        (f != \null && f->readers + f->writers != f->dma_pins);
*/
bool page_cpu_pinned(const struct frame *f)
{
    return f && (uint64_t)f->readers + f->writers != f->dma_pins;
}

/*@ requires \valid(f);
    assigns f->refs;
    ensures \result == OK <==>
      (f->state == USER_PAGE && 0 < \old(f->refs) < UINT32_MAX);
    ensures \result == OK ==> f->refs == \old(f->refs) + 1;
    ensures \result != OK ==> f->refs == \old(f->refs);
*/
int page_ref(struct frame *f)
{
    if (f->state != USER_PAGE || !f->refs)
        return CLOSED;
    if (f->refs == UINT32_MAX)
        return LIMIT;
    ++f->refs;
    return OK;
}

int page_drop(struct buddy *b, struct frame *f)
{
    if (f->state != USER_PAGE || !f->refs || f->pool != b)
        return INVALID;
    if (--f->refs)
        return OK;
    /* 最後の写像よりDMAの寿命が長い場合は、課金ごと固定解除側に引き継ぐ。 */
    if (page_pinned(f))
        return charge_hold(&f->charge);
    release(b, f);
    return OK;
}

/*@ requires \valid(f) && \valid(pin) && \separated(f, pin);
    assigns f->writers, f->readers, *pin;
    ensures \result == OK ==> f->state == USER_PAGE && f->refs > 0 &&
            pin->frame == f && pin->generation == f->generation && pin->identity == pin && !pin->dma;
    ensures \result == OK ==> f->writers == \old(f->writers) + (write ? 1 : 0);
    ensures \result == OK ==> f->readers == \old(f->readers) + (write ? 0 : 1);
    ensures \result != OK ==> f->writers == \old(f->writers) && f->readers == \old(f->readers);
*/
int page_pin(struct frame *f, bool write, struct page_pin *pin)
{
    if (pin->identity)
        return BUSY;
    if (f->state != USER_PAGE || !f->refs)
        return CLOSED;
    uint32_t *count = write ? &f->writers : &f->readers;
    if (*count == UINT32_MAX)
        return LIMIT;
    ++*count;
    *pin = (struct page_pin){.frame = f, .generation = f->generation, .write = write, .identity = pin};
    return OK;
}

/*@ requires \valid(f) && \valid(pin) && \separated(f, pin);
    assigns f->writers, f->readers, f->dma_pins, *pin;
    ensures \result == OK ==> pin->dma && pin->identity == pin && pin->frame == f &&
            f->dma_pins == \old(f->dma_pins) + 1;
    ensures \result != OK ==> f->dma_pins == \old(f->dma_pins) &&
            f->writers == \old(f->writers) && f->readers == \old(f->readers);
*/
int page_pin_dma(struct frame *f, bool write, struct page_pin *pin)
{
    if (f->dma_pins == UINT32_MAX)
        return LIMIT;
    int error = page_pin(f, write, pin);
    if (error)
        return error;
    pin->dma = true;
    ++f->dma_pins;
    return OK;
}

int page_unpin(struct buddy *b, struct page_pin *pin)
{
    struct frame *f = pin->frame;
    if (pin->identity != pin || !f || f->pool != b || f->state != USER_PAGE ||
        f->generation != pin->generation)
        return INVALID;
    uint32_t *count = pin->write ? &f->writers : &f->readers;
    if (!*count || (pin->dma && !f->dma_pins))
        return INVALID;
    if (pin->dma)
        --f->dma_pins;
    --*count;
    *pin = (struct page_pin){0};
    if (!page_pinned(f) && !f->refs)
        release(b, f);
    return OK;
}
