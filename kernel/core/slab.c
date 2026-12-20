#include "pages.h"

/* 最小スロットは16バイト。使用中の印は利用者が書き込む領域から分ける。 */
struct slab_page {
    struct slab *owner;
    struct slab_page *next;
    uint64_t used[4];
    uint32_t live;
    _Alignas(16) unsigned char data[];
};

int slab_init(struct slab *s, struct buddy *pool, size_t bytes)
{
    if (!bytes || bytes > PAGE_SIZE - sizeof(struct slab_page))
        return INVALID;
    *s = (struct slab){ .pool = pool, .stride = (bytes + 15) & ~(size_t)15 };
    return OK;
}

int slab_take(struct slab *s, void **out)
{
    size_t capacity = (PAGE_SIZE - sizeof(struct slab_page)) / s->stride;
    struct slab_page *p = s->pages;
    while (p && p->live == capacity)
        p = p->next;
    if (!p) {
        struct frame *f;
        int error = buddy_take(s->pool, 0, false, &f);
        if (error)
            return error;
        f->state = SLAB_BLOCK;
        p = frame_data(s->pool, f);
        *p = (struct slab_page){ .owner = s, .next = s->pages };
        s->pages = p;
    }
    for (size_t i = 0; i < capacity; ++i) {
        uint64_t bit = UINT64_C(1) << (i % 64);
        if (p->used[i / 64] & bit)
            continue;
        p->used[i / 64] |= bit;
        ++p->live;
        *out = &p->data[i * s->stride];
        page_zero(*out, s->stride);
        return OK;
    }
    return INVALID;
}

/*@ requires 16 <= stride <= PAGE_SIZE - sizeof(struct slab_page);
    assigns \nothing;
    ensures \result != 0 <==> offset % stride == 0 &&
            offset + stride + sizeof(struct slab_page) <= PAGE_SIZE;
    ensures \result != 0 ==> offset / stride < 256;
*/
static bool slot_location(size_t offset, size_t stride)
{
    return offset <= PAGE_SIZE - sizeof(struct slab_page) - stride && offset % stride == 0;
}

int slab_return(struct slab *s, void *slot)
{
    struct frame *f = frame_at(s->pool, slot);
    if (!f || f->state != SLAB_BLOCK)
        return INVALID;
    struct slab_page *p = frame_data(s->pool, f);
    size_t offset = (uintptr_t)slot - (uintptr_t)p->data;
    if (p->owner != s || !slot_location(offset, s->stride))
        return INVALID;
    size_t i = offset / s->stride;
    uint64_t bit = UINT64_C(1) << (i % 64);
    if (!(p->used[i / 64] & bit))
        return INVALID;
    p->used[i / 64] &= ~bit;
    if (--p->live)
        return OK;

    /* Buddyへ返した瞬間からヘッダーは上書きされ得るので、先に一覧から外す。 */
    struct slab_page **link = &s->pages;
    while (*link != p)
        link = &(*link)->next;
    *link = p->next;
    f->state = RAW_BLOCK;
    return buddy_return(s->pool, f, 0);
}
