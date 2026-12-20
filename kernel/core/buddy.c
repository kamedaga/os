#include "pages.h"

/*@ requires order < 32;
    assigns \nothing;
    ensures \result == 1 << order;
    ensures 1 <= \result <= 2147483648;
*/
static uint32_t span(unsigned order)
{
    return UINT32_C(1) << order;
}

/* 配列の先頭が大きな境界に揃うとは限らない。相棒は物理ページ番号で求める。 */
/*@ requires \valid_read(b) && index < b->count && order < 32;
    assigns \nothing;
    ensures \result == NO_FRAME || \result < b->count;
    ensures \result != NO_FRAME ==>
        b->physical / PAGE_SIZE + \result ==
            ((b->physical / PAGE_SIZE + index) ^ (1 << order));
*/
static uint32_t partner(const struct buddy *b, uint32_t index, unsigned order)
{
    uint64_t start = b->physical / PAGE_SIZE;
    uint64_t other = (start + index) ^ span(order);
    return other < start || other - start >= b->count ? NO_FRAME : (uint32_t)(other - start);
}

static void insert(struct buddy *b, uint32_t index, unsigned order)
{
    struct frame *f = &b->frames[index];
    uint32_t *head = &b->head[f->emergency][order];
    f->prev = NO_FRAME;
    f->next = *head;
    f->order = order;
    f->state = FREE_BLOCK;
    if (*head != NO_FRAME)
        b->frames[*head].prev = index;
    *head = index;
}

static void unlink_free(struct buddy *b, uint32_t index)
{
    struct frame *f = &b->frames[index];
    if (f->prev == NO_FRAME)
        b->head[f->emergency][f->order] = f->next;
    else
        b->frames[f->prev].next = f->next;
    if (f->next != NO_FRAME)
        b->frames[f->next].prev = f->prev;
    f->state = INTERIOR;
}

int buddy_init(struct buddy *b, void *base, uint64_t physical, struct frame *frames,
               uint32_t count, uint32_t reserve)
{
    if (!base || !frames || !count || reserve > count ||
        ((uintptr_t)base | physical) % PAGE_SIZE ||
        physical >= (UINT64_C(1) << 52) ||
        (uint64_t)count * PAGE_SIZE > (UINT64_C(1) << 52) - physical)
        return INVALID;
    *b = (struct buddy){ .base = base, .physical = physical, .frames = frames,
                         .count = count, .split = count - reserve,
                         .available = {count - reserve, reserve} };
    for (unsigned i = 0; i < BUDDY_ORDERS; ++i)
        b->head[0][i] = b->head[1][i] = NO_FRAME;
    for (uint32_t i = 0; i < count; ++i)
        frames[i] = (struct frame){ .pool = b, .emergency = i >= b->split };

    for (uint32_t i = 0; i < count;) {
        uint32_t end = i < b->split ? b->split : count;
        unsigned order = 0;
        while (order + 1 < BUDDY_ORDERS && span(order + 1) <= end - i &&
               (physical / PAGE_SIZE + i) % span(order + 1) == 0)
            ++order;
        insert(b, i, order);
        i += span(order);
    }
    return OK;
}

/*@ requires bytes > 0 && length > 0;
    assigns \nothing;
    ensures \result != 0 <==> a < b + length && b < a + bytes;
*/
static bool physical_overlaps(uint64_t a, uint64_t bytes, uint64_t b, uint64_t length)
{
    /* 終端が表現範囲を越える入力でも、開始位置の差だけで重複を判断する。 */
    return a >= b ? a - b < length : b - a < bytes;
}

int buddy_append(struct buddy *root, struct buddy *area, void *base, uint64_t pa,
                 struct frame *frames, uint32_t count)
{
    if (!count)
        return INVALID;
    uint64_t bytes = (uint64_t)count * PAGE_SIZE;
    for (struct buddy *p = root; p; p = p->next) {
        uint64_t length = (uint64_t)p->count * PAGE_SIZE;
        if (area == p || physical_overlaps(pa, bytes, p->physical, length))
            return INVALID;
    }
    int error = buddy_init(area, base, pa, frames, count, 0);
    if (error)
        return error;
    /* 課金とpinの照合には共通のpoolを使う。相棒の探索だけを各領域に閉じる。 */
    for (uint32_t i = 0; i < count; ++i)
        frames[i].pool = root;
    area->next = root->next;
    root->next = area;
    return OK;
}

uint64_t buddy_pages(const struct buddy *b)
{
    uint64_t count = 0;
    for (; b; b = b->next)
        count += b->count;
    return count;
}

static const struct buddy *containing(const struct buddy *b, const struct frame *f)
{
    for (; b; b = b->next) {
        uintptr_t offset = (uintptr_t)f - (uintptr_t)b->frames;
        if (offset % sizeof *f == 0 && offset / sizeof *f < b->count)
            return b;
    }
    return NULL;
}

int buddy_take(struct buddy *b, unsigned order, bool recovery, struct frame **out)
{
    if (order >= BUDDY_ORDERS)
        return INVALID;
    unsigned found = order;
    /* 小さい空きブロックから使い、大きな連続領域を複数ページの割当用に残す。 */
    for (; found < BUDDY_ORDERS; ++found)
        for (struct buddy *p = b; p; p = p->next)
            if (p->head[recovery][found] != NO_FRAME) {
                b = p;
                goto available;
            }
    return NO_MEMORY;
available:;
    uint32_t index = b->head[recovery][found];
    unlink_free(b, index);
    while (found > order) {
        --found;
        insert(b, index + span(found), found);
    }
    struct frame *f = &b->frames[index];
    f->state = RAW_BLOCK;
    f->order = order;
    b->available[recovery] -= span(order);
    *out = f;
    return OK;
}

int buddy_return(struct buddy *b, struct frame *f, unsigned order)
{
    b = (struct buddy *)containing(b, f);
    if (!b || f->state != RAW_BLOCK ||
        order != f->order || order >= BUDDY_ORDERS)
        return INVALID;
    uint32_t index = (uint32_t)(f - b->frames);
    f->state = INTERIOR;
    b->available[f->emergency] += span(order);
    while (order + 1 < BUDDY_ORDERS) {
        uint32_t peer = partner(b, index, order);
        if (peer == NO_FRAME)
            break;
        struct frame *other = &b->frames[peer];
        if (other->state != FREE_BLOCK || other->order != order ||
            other->emergency != f->emergency)
            break;
        unlink_free(b, peer);
        if (peer < index)
            index = peer;
        ++order;
    }
    insert(b, index, order);
    return OK;
}

void *frame_data(const struct buddy *b, const struct frame *f)
{
    b = containing(b, f);
    return b->base + (size_t)(f - b->frames) * PAGE_SIZE;
}

uint64_t frame_phys(const struct buddy *b, const struct frame *f)
{
    b = containing(b, f);
    return b->physical + (uint64_t)(f - b->frames) * PAGE_SIZE;
}

struct frame *frame_at(const struct buddy *b, const void *address)
{
    for (; b; b = b->next) {
        uintptr_t offset = (uintptr_t)address - (uintptr_t)b->base;
        if (offset / PAGE_SIZE < b->count)
            return &b->frames[offset / PAGE_SIZE];
    }
    return NULL;
}

void *buddy_direct(const struct buddy *b, uint64_t pa)
{
    for (; b; b = b->next)
        if ((pa - b->physical) / PAGE_SIZE < b->count)
            return b->base + (pa - b->physical);
    return NULL;
}
