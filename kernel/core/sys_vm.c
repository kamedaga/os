#include "entry_internal.h"
#include "vm_internal.h"

enum allocation { MEMORY_FD, PAGER_FD, DMA_BUFFER_FD };

static int populate_buffer(struct shared_memory *m, uint64_t alignment)
{
    /* 物理的な連続性は要求せず、指定した整列は装置へ渡すIOVAで保証する。
     * 降順なら疎なページ列の先頭に挿入でき、毎回末尾まで走査せずに済む。 */
    m->dma_alignment = alignment;
    for (uint64_t end = m->size; end; end -= PAGE_SIZE) {
        struct memory_record *record;
        uint64_t request;
        int error = memory_fault(m, end - PAGE_SIZE, &record, &request);
        if (error) {
            memory_put(m);
            return error;
        }
    }
    return OK;
}

static int64_t create(struct sys_context *c, enum allocation kind)
{
    /* DMA用も通常のMemory FDとして共有する。全ページの確保前には公開しない。 */
    bool buffer = kind == DMA_BUFFER_FD;
    struct pacha_alloc a = buffer ? c->in.buffer.allocation : c->in.alloc;
    uint16_t type = kind == PAGER_FD ? OBJ_PAGER : OBJ_MEMORY;
    struct factory *owner;
    int error = sys_factory(c, &a.create, type, &owner);
    if (error)
        return error;
    if (type == OBJ_PAGER && a.amount > UINT32_MAX)
        return LIMIT;
    uint32_t fd;
    error = fd_find(sys_files(c), 0, &fd);
    if (error)
        return error;
    struct sys_node *n = sys_new(c->runtime, type);
    if (!n)
        return NO_MEMORY;
    struct object *object;
    if (type == OBJ_MEMORY) {
        error = memory_create(&n->memory, c->runtime->vm, owner, a.amount);
        if (!error && buffer)
            error = populate_buffer(&n->memory, c->in.buffer.alignment);
        object = &n->memory.object;
    } else {
        error = pager_create(&n->pager, c->runtime->vm, owner, a.amount);
        object = &n->pager.object;
    }
    if (error) {
        sys_free(c->runtime, n);
        return error;
    }
    object->flags = SYS_MANAGED;
    struct capability cap = {object, a.create.rights};
    if (fd_install(sys_files(c), fd, &cap, buffer ? NO_INHERIT : 0))
        __builtin_trap();
    return fd;
}

int64_t sys_dma_buffer(struct sys_context *c)
{
    const struct pacha_buffer *a = &c->in.buffer;
    uint64_t bytes = a->allocation.amount, alignment = a->alignment;
    if (!bytes || bytes % PAGE_SIZE || alignment < PAGE_SIZE || (alignment & (alignment - 1)))
        return INVALID;
    if (bytes > DMA_BATCH_BYTES || alignment > DMA_MAX_ALIGNMENT)
        return LIMIT;
    if (a->allocation.create.rights & ~(R_READ | R_WRITE | R_DMA | R_INSPECT | R_FLAGS | R_DUP | R_TRANSFER))
        return DENIED;
    return create(c, DMA_BUFFER_FD);
}

static int map(struct sys_context *c, struct address_space *s)
{
    struct pacha_mapping entries[PACHA_BATCH];
    struct vm_region regions[PACHA_BATCH];
    int error = sys_list(c, c->in.list, entries, sizeof *entries);
    if (error)
        return error;
    for (unsigned i = 0; i < c->in.list.count; ++i) {
        struct pacha_mapping *p = &entries[i];
        if (p->reserved || p->placement > VM_HINT || p->private_copy > 1 || p->source < -1)
            return INVALID;
        const struct capability *cap = sys_cap(c, p->source);
        if (p->source >= 0 && !cap)
            return BAD_FD;
        regions[i] = (struct vm_region){p->address, p->bytes, p->offset,
            p->protection, p->ceiling, p->placement, p->private_copy, cap};
    }
    return vm_map(s, regions, c->in.list.count, c->out.words, &c->runtime->collect);
}

static int64_t memory_op(struct sys_context *c)
{
    uint64_t op = c->regs.rdi;
    if (op == PACHA_MEMORY_CREATE)
        return create(c, MEMORY_FD);
    /* 編集区間で確定した写像だけを観測する。照会後の新規写像を
     * 制限する必要がある呼出側は、照会とその公開を同じ排他で保護する。 */
    if (op == PACHA_MEMORY_WRITE_MAPPED)
        return ((struct shared_memory *)c->target)->write_mappings != 0;
    if (op == PACHA_MEMORY_RESIZE)
        return memory_resize((struct shared_memory *)c->target, c->in.value.value);
    struct pacha_range r = c->in.range;
    if (op == PACHA_MEMORY_DISCARD)
        return memory_discard((struct shared_memory *)c->target, r.address, r.bytes);
    struct task *target = (struct task *)c->target;
    struct address_space *s = target->space;
    if (target->replacing)
        return BUSY;
    if (!s || target->state == EXITED)
        return CLOSED;
    switch (op) {
    case PACHA_MEMORY_MAP: return map(c, s);
    case PACHA_MEMORY_UNMAP: return vm_unmap(s, r.address, r.bytes, &c->runtime->collect);
    /* 権限と保護キーの変更では、表を分割・再統合しても写像とページの
     * 保持は変わらず、空間の外へ最後の参照を返すことはない。 */
    case PACHA_MEMORY_KEY: return space_key(s, r.address, r.bytes, c->in.key.key);
    case PACHA_MEMORY_PROTECT:
        if (c->in.protect.reserved)
            return INVALID;
        return space_protect(s, r.address, r.bytes, c->in.protect.protection);
    case PACHA_MEMORY_MOVE:
        c->runtime->collect = true;
        c->out.value.value = c->in.move.dest;
        return space_move(s, r.address, c->in.move.dest, r.bytes);
    case PACHA_MEMORY_QUERY: {
        struct vm_info info;
        int error = space_query(s, c->in.value.value, &info);
        if (!error)
            c->out.region = (struct pacha_region){info.start, info.end, info.offset, info.id,
                info.protection, info.ceiling, info.private, info.resident, info.detached, info.key};
        return error;
    }
    case PACHA_MEMORY_ADVISE:
        c->runtime->collect = true;
        return space_regenerate(s, r.address, r.bytes);
    default: return INVALID;
    }
}

static int writeback(struct sys_context *c, struct pager *p, struct shared_memory *m)
{
    struct pacha_writeback a = c->in.writeback;
    struct pacha_range r = a.output;
    if (r.address % 8 || !r.bytes || r.bytes % sizeof(struct write_page))
        return INVALID;
    if (r.bytes > PACHA_IO_BYTES)
        return LIMIT;
    struct user_span span = {0};
    int error = user_pin(sys_space(c), r.address, r.bytes, true, &span);
    if (error)
        return error;
    /* 書戻し中の内容は変更され得る。出力は固定済みの退避用コピーだけから作る。 */
    void *pages;
    error = kernel_alloc(sys_ram(c), c->thread->task->object.owner, r.bytes, &pages);
    if (!error) {
        uint32_t count;
        error = pager_writeback_begin(p, m, a.target.offset, a.target.bytes, (struct write_page *)pages,
                    r.bytes / sizeof(struct write_page), &count, &c->out.written.id);
        if (!error) {
            c->out.written.count = count;
            user_write(&span, pages, count * sizeof(struct write_page));
        }
        kernel_free(sys_ram(c), pages);
    }
    user_unpin(&span);
    return error;
}

int sys_page_request(struct sys_context *c)
{
    struct page_request r;
    int error = pager_receive((struct pager *)c->target, &r);
    if (!error) {
        struct pager_link *l = pager_for(r.memory, r.offset);
        c->out.fault = (struct pacha_fault){r.id, r.offset, PAGE_SIZE, l->cookie};
    }
    return error;
}

int64_t sys_vm(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_MEMORY)
        return memory_op(c);
    struct pager *p = (struct pager *)c->target;
    switch (c->regs.rdi) {
    case PACHA_PAGER_CREATE: return create(c, PAGER_FD);
    case PACHA_PAGER_ATTACH: case PACHA_PAGER_WRITEBACK_BEGIN: {
        struct pacha_attachment a = c->in.attachment;
        if (a.reserved)
            return INVALID;
        const struct capability *cap = sys_cap(c, a.memory);
        if (!cap || cap->object->type != OBJ_MEMORY)
            return BAD_FD;
        struct shared_memory *m = (struct shared_memory *)cap->object;
        if (c->regs.rdi == PACHA_PAGER_WRITEBACK_BEGIN)
            return writeback(c, p, m);
        int error = pager_attach(p, cap, a.offset, a.bytes);
        if (!error)
            pager_for(m, a.offset)->cookie = a.cookie;
        return error;
    }
    case PACHA_PAGER_DETACH:
        if (c->in.value.value > INT32_MAX)
            return BAD_FD;
        return pager_release(p, sys_cap(c, c->in.value.value));
    case PACHA_PAGER_RECEIVE: {
        int error = sys_page_request(c);
        return error == AGAIN ? sys_delay(c, c->in.value.value) : error;
    }
    case PACHA_PAGER_SUPPLY: {
        struct pacha_supply a = c->in.supply;
        if (a.mode > PACHA_SHARE_BATCH)
            return INVALID;
        const struct capability *cap = sys_cap(c, a.source);
        if (!cap)
            return BAD_FD;
        if (a.mode != PACHA_SHARE_BATCH)
            return pager_supply_fd(p, a.id, cap, a.offset, a.mode == PACHA_SHARE);

        /* 一部でも公開する前に可変長の入力を全て取り込む。 */
        struct pacha_list list;
        uint64_t offsets[PACHA_BATCH];
        int error = user_read(sys_space(c), a.offset, &list, sizeof list);
        if (error)
            return error;
        error = sys_list(c, list, offsets, sizeof *offsets);
        if (error)
            return error;
        return pager_share_batch(p, a.id, cap, offsets, list.count);
    }
    case PACHA_PAGER_FAIL:
        if (c->in.failure.reserved)
            return INVALID;
        return pager_fail(p, c->in.failure.id, c->in.failure.reason);
    case PACHA_PAGER_WRITEBACK_END:
        if (c->in.saved.success > 1)
            return INVALID;
        return pager_writeback_end(p, c->in.saved.id, c->in.saved.success);
    default: return INVALID;
    }
}
