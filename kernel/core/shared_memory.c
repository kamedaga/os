#include "vm_internal.h"

#ifdef __FRAMAC__
/* 原子操作は逐次証明の範囲外。32ビットの参照数とは別の型で宣言する。 */
extern uint64_t vm_id_load(const uint64_t *, int);
extern bool vm_id_cas(uint64_t *, uint64_t *, uint64_t, bool, int, int);
#define __atomic_load_n vm_id_load
#define __atomic_compare_exchange_n vm_id_cas
#endif

int vm_issue_id(struct vm_pool *pool, uint64_t *id)
{
    /* 別々の空間とポートから同時に採番できる。内容の公開は各対象の排他が担う。 */
    uint64_t value = __atomic_load_n(&pool->next_id, __ATOMIC_RELAXED);
    while (value != UINT64_MAX) {
        if (__atomic_compare_exchange_n(&pool->next_id, &value, value + 1, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            *id = value + 1;
            return OK;
        }
    }
    return LIMIT;
}

int vm_pool_init(struct vm_pool *pool, struct buddy *ram)
{
    *pool = (struct vm_pool){ .ram = ram };
    if (slab_init(&pool->tables, ram, sizeof(struct vm_table)) ||
        slab_init(&pool->mappings, ram, sizeof(struct vm_mapping)) ||
        slab_init(&pool->records, ram, sizeof(struct memory_record)) ||
        slab_init(&pool->links, ram, sizeof(struct pager_link)) ||
        slab_init(&pool->write_aliases, ram, sizeof(struct vm_write_alias)))
        return INVALID;
    return OK;
}

_Static_assert(offsetof(struct vm_write_alias, charge) == 0, "Alias must begin with a charge");

/* 各型の先頭に課金記録を置く。Slabの空き領域を使用者へ二重に課金しない。 */
_Static_assert(offsetof(struct vm_table, charge) == 0 &&
               offsetof(struct vm_mapping, charge) == 0 &&
               offsetof(struct memory_record, charge) == 0 &&
               offsetof(struct pager_link, charge) == 0, "VM slab records must begin with a charge");

int vm_slot(struct slab *slab, struct factory *owner, void **out)
{
    struct charge pending = {0};
    int error = charge_reserve(owner, (struct budget){slab->stride, 0}, &pending);
    if (error)
        return error;
    void *slot = NULL;
    error = slab_take(slab, &slot);
    if (!error)
        error = charge_publish(&pending, (struct charge *)slot);
    if (error) {
        if (slot)
            slab_return(slab, slot);
        memory_refund(&pending);
        return error;
    }
    *out = slot;
    return OK;
}

void vm_unslot(struct slab *slab, void *slot)
{
    memory_refund((struct charge *)slot);
    if (slab_return(slab, slot))
        __builtin_trap();
}

int memory_create(struct shared_memory *m, struct vm_pool *pool, struct factory *f, uint64_t bytes)
{
    if (bytes > USER_END)
        return INVALID;
    *m = (struct shared_memory){ .size = bytes, .pool = pool };
    int error = charge_reserve(f, (struct budget){sizeof *m, 0}, &m->body);
    if (error)
        return error;
    error = charge_commit(&m->body);
    if (error) {
        memory_refund(&m->body);
        return error;
    }
    object_init(&m->object, OBJ_MEMORY, f);
    return OK;
}

/* 連続しない参照でも全ページを辿らずに済むよう、各256 KiB区間の
 * 先頭の実体だけを別の列にもつなぐ。穴には索引用の領域も確保しない。 */
static uint64_t block(uint64_t offset)
{
    return offset / (64 * PAGE_SIZE);
}

static struct memory_record **block_position(struct shared_memory *m, uint64_t offset)
{
    struct memory_record **p = &m->blocks;
    while (*p && block((*p)->offset) < block(offset))
        p = &(*p)->next_block;
    return p;
}

static struct memory_record **position(struct shared_memory *m, uint64_t offset)
{
    struct memory_record **p = &m->records;
    if (m->cursor && m->cursor->offset < offset)
        p = &m->cursor->next;
    if (*p && block((*p)->offset) < block(offset)) {
        for (struct memory_record *r = m->blocks; r && r->offset < offset; r = r->next_block)
            p = &r->next;
    }
    while (*p && (*p)->offset < offset)
        p = &(*p)->next;
    return p;
}

struct memory_record *memory_find(struct shared_memory *m, uint64_t offset)
{
    if (m->cursor && m->cursor->offset == offset)
        return m->cursor;
    struct memory_record *r = *position(m, offset);
    if (!r || r->offset != offset)
        return NULL;
    m->cursor = r;
    return r;
}

int memory_install(struct shared_memory *m, uint64_t offset, struct frame *page,
                   struct memory_record **out)
{
    struct memory_record **p = position(m, offset);
    if (*p && (*p)->offset == offset)
        return BUSY;
    void *slot;
    int error = vm_slot(&m->pool->records, m->object.owner, &slot);
    if (error)
        return error;
    struct memory_record *r = slot;
    r->offset = offset;
    r->page = page;
    /* 同一区間に直前のレコードがあれば、新しい先頭にはなり得ない。 */
    if (!m->cursor || m->cursor->offset > offset || block(m->cursor->offset) != block(offset)) {
        struct memory_record **head = block_position(m, offset);
        if (!*head || block((*head)->offset) != block(offset)) {
            r->next_block = *head;
            *head = r;
        } else if ((*head)->offset > offset) {
            r->next_block = (*head)->next_block;
            (*head)->next_block = NULL;
            *head = r;
        }
    }
    r->next = *p;
    *p = r;
    m->cursor = r;
    *out = r;
    return OK;
}

int memory_fault(struct shared_memory *m, uint64_t offset, struct memory_record **out, uint64_t *id)
{
    struct memory_record *r = memory_find(m, offset);
    if (r) {
        if (r->lent)
            return BUSY;
        *out = r;
        return OK;
    }
    struct pager_link *link = pager_for(m, offset);
    if (link)
        return pager_request_page(link, offset, id);
    struct frame *page;
    int error = page_new(m->pool->ram, m->object.owner, &page);
    if (error)
        return error;
    error = memory_install(m, offset, page, out);
    if (error)
        page_drop(m->pool->ram, page);
    return error;
}

static void remove_records(struct shared_memory *m, uint64_t start, uint64_t end)
{
    /* 削除時に探索の起点が解放されても次回は必ず先頭から辿れる。 */
    m->cursor = NULL;
    struct memory_record **p = position(m, start);
    struct memory_record **head = block_position(m, start);
    /* 最初の区間の先頭が残る場合、その次の区間から索引を更新する。 */
    if (*head && (*head)->offset < start)
        head = &(*head)->next_block;
    while (*p && (*p)->offset < end) {
        struct memory_record *r = *p;
        *p = r->next;
        if (*head == r) {
            if (r->next && block(r->next->offset) == block(r->offset)) {
                r->next->next_block = r->next_block;
                *head = r->next;
            } else {
                *head = r->next_block;
            }
        }
        if (r->origin) {
            /* 貸出中の元記録は固定済み。参照を外す前に利用を再開できる状態へ戻す。 */
            if (r->destination) {
                struct memory_record **alias = &r->page->shares;
                while (*alias != r)
                    alias = &(*alias)->next_share;
                *alias = r->next_share;
            } else {
                memory_find(r->origin, r->origin_offset)->lent = false;
            }
            memory_put(r->origin);
        }
        page_drop(m->pool->ram, r->page);
        vm_unslot(&m->pool->records, r);
    }
}

int memory_reap(struct shared_memory *m)
{
    if (!object_dead(&m->object) || m->body.state != CHARGED)
        return BUSY;
    while (m->links) {
        struct pager_link *link = m->links;
        if (link->port)
            return BUSY;
        m->links = link->next_memory;
        vm_unslot(&m->pool->links, link);
    }
    remove_records(m, 0, USER_END);
    memory_refund(&m->body);
    return OK;
}

bool memory_put(struct shared_memory *m)
{
    if (!object_put(&m->object))
        return false;
    if (memory_reap(m) != OK)
        __builtin_trap();
    return true;
}

static int change(struct shared_memory *m, uint64_t start, uint64_t end, enum alias_op op)
{
    for (struct memory_record *r = *position(m, page_base(start)); r && r->offset < end; r = r->next) {
        /* 共有先の撤去だけならDMA元の物理ページもその参照も残る。 */
        if (r->writeback || r->lent ||
            (r->destination ? page_cpu_pinned(r->page) : page_pinned(r->page)))
            return BUSY;
        /* 共有先の縮小で元ページの末尾まで消してはならない。 */
        if (r->page->shares && (!r->destination || r->offset < start))
            return BUSY;
        if (op == DISCARD && r->dirty && pager_for(m, r->offset))
            return BUSY;
    }
    int error = vm_aliases(m, start, end, op);
    if (error)
        return error;
    pager_cancel_range(m, page_base(start), end, op == DISCARD);
    remove_records(m, rounded_size(start), end);
    return OK;
}

int memory_resize(struct shared_memory *m, uint64_t bytes)
{
    if (bytes > USER_END)
        return INVALID;
    if (bytes == m->size)
        return OK;
    /* 拡張時も旧末尾の余りを消す。末尾のページ内ならCPUは論理長の外にも書ける。 */
    uint64_t start = bytes < m->size ? bytes : m->size;
    uint64_t end = rounded_size(m->size);
    if (start < end) {
        int error = change(m, start, end, TRUNCATE);
        if (error)
            return error;
    }
    m->size = bytes;
    return OK;
}

int memory_discard(struct shared_memory *m, uint64_t offset, uint64_t bytes)
{
    if (!bytes || offset % PAGE_SIZE || bytes % PAGE_SIZE ||
        offset >= m->size || bytes > rounded_size(m->size) - offset)
        return INVALID;
    return change(m, offset, offset + bytes, DISCARD);
}
