#include "entry_internal.h"

#ifdef __FRAMAC__
extern bool device_held(const bool *, int);
#define __atomic_load_n device_held
#endif

int device_install(struct sys_runtime *rt, struct device_bus *bus, struct fd_table *files, uint32_t fd)
{
    if (rt->devices || !bus || !bus->ops || bus->count > DEVICE_SLOTS)
        return INVALID;
    /* 列挙・取得の入口は起動Taskだけに渡す。装置の委譲でこの権限を渡さない。 */
    object_init(&bus->root, OBJ_DEVICE, NULL);
    struct capability root = {&bus->root, R_INSPECT | R_CLAIM};
    int error = fd_install(files, fd, &root, NO_INHERIT);
    if (!error)
        rt->devices = bus;
    return error;
}

/*@ assigns \nothing;
    ensures \result != 0 <==>
        (length > 0 && start + bytes <= UINT64_MAX && start <= address &&
         address + length <= start + bytes);
*/
bool device_contains(uint64_t start, uint64_t bytes, uint64_t address, uint64_t length)
{
    return length && bytes <= UINT64_MAX - start && address >= start &&
           length <= bytes && address - start <= bytes - length;
}

static bool overlaps(struct pacha_range a, struct pacha_range b)
{
    return b.bytes && a.address < b.address + b.bytes && b.address < a.address + a.bytes;
}

static int check_mmio(const struct device_slot *s, const struct pacha_mmio *a)
{
    struct pacha_range r = a->range;
    if (!r.bytes || r.bytes > UINT64_MAX - r.address || (r.address | r.bytes) % PAGE_SIZE)
        return INVALID;
    /* 表がBARの一部だけでも同じページは公開できない。UCに統一しWB別名を作らない。 */
    if (a->attributes != PACHA_UC || overlaps(r, s->table) || overlaps(r, s->pending))
        return DENIED;
    for (unsigned i = 0; i < 6; ++i) {
        const struct pacha_resource *bar = &s->bars[i];
        if (bar->kind == PACHA_MMIO_BAR && device_contains(bar->start, bar->bytes, r.address, r.bytes))
            return OK;
    }
    return DENIED;
}

int device_mapping(const struct capability *cap, uint64_t offset, uint64_t length,
                   unsigned ceiling, bool private)
{
    if (!(cap->object->flags & SYS_MANAGED))
        return BAD_FD;
    const struct device *d = (const struct device *)cap->object;
    if (d->kind != DEVICE_MMIO)
        return BAD_FD;
    uint64_t need = R_READ | ((ceiling & VM_WRITE) ? R_WRITE : 0);
    if (private || (ceiling & VM_EXEC) || (cap->rights & need) != need)
        return DENIED;
    return device_contains(0, d->range.bytes, offset, length) ? OK : INVALID;
}

void device_unmap(struct device *d)
{
    /* マッピングが最後の参照なら、TLB撤去後のこの時点で初めて再割当できる。 */
    sys_put(d->runtime, &d->object);
}

static bool valid_access(const struct pacha_access *a)
{
    return !a->reserved && a->space <= PACHA_PCI_CONFIG && a->write <= 1 &&
           (a->width == 1 || a->width == 2 || a->width == 4) && a->offset % a->width == 0 &&
           (!a->write || !(a->value >> (8 * a->width)));
}

static int access_device(struct device_bus *bus, struct device_slot *s,
                         const struct pacha_access *a, uint64_t *value)
{
    /* 8042の出力ポート操作にはCPUリセットも含まれる。受信と状態確認の
     * 1バイトだけを許可し、PCI設定空間との取り違えもここで拒否する。 */
    if (s == bus->keyboard && (a->space != PACHA_PORT_IO || a->write || a->width != 1))
        return DENIED;
    if (a->space == PACHA_PCI_CONFIG) {
        /* BAR再配置、バスマスタ、割込み先の変更は全て経路管理側に閉じる。 */
        if (a->write || !device_contains(0, s->info.bytes, a->offset, a->width))
            return DENIED;
        return bus->ops->access(s, a, value);
    }
    for (unsigned i = 0; i < 6; ++i) {
        const struct pacha_resource *bar = &s->bars[i];
        if (bar->kind == PACHA_IO_BAR && device_contains(bar->start, bar->bytes, a->offset, a->width))
            return bus->ops->access(s, a, value);
    }
    return DENIED;
}

static int select_irq(const struct device_slot *s, uint64_t line)
{
    uint32_t mode = (uint32_t)line, index = (uint32_t)(line >> 32);
    if (mode != PACHA_INTX && mode != PACHA_MSI && mode != PACHA_MSIX)
        return INVALID;
    if (!(s->modes & mode))
        return DENIED;
    if (mode == PACHA_MSIX ? index >= s->entries : index != 0)
        return INVALID;
    return s->irq ? BUSY : OK;
}

static int attach(struct sys_context *c, struct device *d)
{
    struct device_bus *bus = c->runtime->devices;
    const union sys_record *in = &c->in;
    struct device_slot *s = d->slot;
    if (s->held || dma_held(s))
        return IO;
    if (d->kind == DEVICE_OWNER) {
        if ((in->create.rights & R_DMA) && !s->dma)
            return DENIED;
        if (s->owner)
            return BUSY;
        int error = bus->ops->claim(s);
        if (!error)
            s->owner = d;
        return error;
    }
    if (d->kind == DEVICE_MMIO) {
        int error = check_mmio(s, &in->mmio);
        if (error)
            return error;
        d->range = in->mmio.range;
    } else if (d->kind == DEVICE_IRQ) {
        int error = select_irq(s, in->alloc.amount);
        if (error)
            return error;
        d->line = in->alloc.amount;
    }
    /* 子ごとに親を保持する。FD転送や異なるTaskへのmapでも所有権を失わない。 */
    struct device *parent = d->kind == DEVICE_MAP ? s->pool : s->owner;
    int error = object_get(&parent->object);
    if (error)
        return error;
    if (d->kind == DEVICE_POOL || d->kind == DEVICE_MAP) {
        error = dma_attach(c, d);
        if (error) {
            sys_put(c->runtime, &parent->object);
            return error;
        }
    }
    ++parent->children;
    if (d->kind == DEVICE_IRQ)
        s->irq = d;
    return OK;
}

static int64_t create(struct sys_context *c, struct device_slot *s, enum device_kind kind)
{
    const struct pacha_create *a = &c->in.create;
    uint64_t allowed = R_FLAGS | R_DUP | R_TRANSFER | R_INSPECT;
    switch (kind) {
    case DEVICE_OWNER: allowed |= R_CONFIG | R_MAP | R_IRQ | R_DMA; break;
    case DEVICE_IRQ: allowed |= R_CONFIG | R_WAIT; break;
    case DEVICE_MMIO: allowed |= R_READ | R_WRITE; break;
    case DEVICE_POOL: allowed |= R_CONFIG | R_DMA; break;
    case DEVICE_MAP: allowed |= R_CONFIG; break;
    }
    if (a->rights & ~allowed)
        return DENIED;
    struct factory *owner;
    int error = sys_factory(c, a, OBJ_DEVICE, &owner);
    uint32_t fd;
    if (!error)
        error = fd_find(sys_files(c), 0, &fd);
    if (error)
        return error;
    struct sys_node *n = sys_new(c->runtime, OBJ_DEVICE);
    if (!n)
        return NO_MEMORY;
    struct device *d = &n->device;
    d->kind = kind;
    d->runtime = c->runtime;
    d->slot = s;
    object_init(&d->object, OBJ_DEVICE, owner);
    d->object.flags = SYS_MANAGED;
    /* 失敗し得る課金とFD枠の検査を先に済ませ、ハードウェア変更後の公開を保証する。 */
    error = charge_reserve(owner, (struct budget){sizeof *d, 0}, &d->body);
    if (!error)
        error = charge_commit(&d->body);
    if (!error)
        error = attach(c, d);
    if (error) {
        if (d->body.state != EMPTY)
            memory_refund(&d->body);
        sys_free(c->runtime, n);
        return error;
    }
    struct capability cap = {&d->object, a->rights};
    if (fd_install(sys_files(c), fd, &cap, NO_INHERIT))
        __builtin_trap();
    if (kind == DEVICE_MAP) {
        c->out.dma_result = (struct pacha_dma_result){.fd = (int32_t)fd, .iova = d->range.address};
        return OK;
    }
    return fd;
}

static int retire(struct device_bus *bus, struct device *d, bool last)
{
    struct device_slot *s = d->slot;
    if (d->children)
        return BUSY;
    int error = OK;
    if (d->kind == DEVICE_OWNER) {
        error = bus->ops->release(s);
        s->owner = NULL;
    } else {
        struct device *parent = d->kind == DEVICE_MAP ? s->pool : s->owner;
        if (d->kind == DEVICE_IRQ) {
            error = device_pause(bus, d);
            s->irq = NULL;
        } else if (d->kind == DEVICE_MAP || d->kind == DEVICE_POOL) {
            error = dma_detach(d, last);
            if (error)
                return error;
        }
        --parent->children;
        sys_put(d->runtime, &parent->object);
    }
    /* 最後のFDが消えても停止未確認の記録は起動時の表に残す。古いFDは再取得後も無効。 */
    d->retired = true;
    if (error)
        s->held = true;
    return error;
}

bool device_reap(struct device_bus *bus, struct device *d)
{
    if (!object_dead(&d->object))
        return false;
    if (!d->retired)
        retire(bus, d, true);
    /* DMA停止の確認待ちはFDがなくても回収担当から再び辿れるように残す。 */
    if (!d->retired)
        return false;
    memory_refund(&d->body);
    return true;
}

static int64_t root_call(struct sys_context *c, struct device_bus *bus)
{
    if (c->regs.rdi == PACHA_DEVICE_LIST) {
        struct pacha_cursor cursor = c->in.cursor;
        if (cursor.kind == PACHA_I8042 && !cursor.cursor) {
            if (!bus->keyboard)
                return AGAIN;
            c->out.resource = bus->keyboard->info;
            return OK;
        }
        if (cursor.kind != PACHA_PCI || cursor.cursor > bus->count)
            return INVALID;
        if (cursor.cursor == bus->count)
            return AGAIN;
        c->out.resource = bus->slots[cursor.cursor]->info;
        if (cursor.cursor + 1 < bus->count)
            c->out.resource.next = cursor.cursor + 1;
        return OK;
    }
    if (c->regs.rdi == PACHA_DEVICE_CLAIM) {
        if (bus->keyboard && bus->keyboard->info.id == c->in.alloc.amount)
            return create(c, bus->keyboard, DEVICE_OWNER);
        for (unsigned i = 0; i < bus->count; ++i)
            if (bus->slots[i]->info.id == c->in.alloc.amount)
                return create(c, bus->slots[i], DEVICE_OWNER);
        return INVALID;
    }
    return BAD_FD;
}

static int64_t irq_call(struct sys_context *c, struct device *d)
{
    struct device_bus *bus = c->runtime->devices;
    if (c->regs.rdi == PACHA_DEVICE_ACK)
        return device_ack(bus, d, c->in.value.value);
    if (c->regs.rdi != PACHA_DEVICE_ROUTE)
        return BAD_FD;
    struct pacha_route r = c->in.route;
    if (r.reserved || !r.mask)
        return INVALID;
    const struct capability *cap = sys_cap(c, r.endpoint);
    if (!cap || cap->object->type != OBJ_ENDPOINT)
        return BAD_FD;
    if (!(cap->rights & R_SEND))
        return DENIED;
    return device_route(bus, d, (struct endpoint *)cap->object, r.mask);
}

static int inspect(struct sys_context *c, const struct device_slot *s)
{
    uint64_t i = c->in.value.value;
    if (i == PACHA_IRQ_INFO)
        c->out.resource = (struct pacha_resource){
            .id = s->info.id, .kind = PACHA_INTERRUPTS, .bytes = s->entries, .attributes = s->modes,
        };
    else if (i == PACHA_DMA_INFO)
        c->out.resource = (struct pacha_resource){
            .id = s->info.id, .kind = PACHA_DMA_WINDOW, .start = DMA_BASE,
            .bytes = s->dma ? s->dma->window_bytes : 0, .attributes = DMA_BATCH_BYTES,
        };
    else if (i < 6 && s->bars[i].bytes)
        c->out.resource = s->bars[i];
    else
        return INVALID;
    return OK;
}

static int64_t owner_call(struct sys_context *c, struct device_slot *s)
{
    switch (c->regs.rdi) {
    case PACHA_DEVICE_INSPECT: return inspect(c, s);
    case PACHA_DEVICE_ACCESS:
        return access_device(c->runtime->devices, s, &c->in.access, &c->out.value.value);
    case PACHA_DEVICE_MMIO: return create(c, s, DEVICE_MMIO);
    case PACHA_DEVICE_BUFFER: return sys_dma_buffer(c);
    case PACHA_DEVICE_POOL: return create(c, s, DEVICE_POOL);
    case PACHA_DEVICE_IRQ: return create(c, s, DEVICE_IRQ);
    default: return BAD_FD;
    }
}

int64_t sys_device(struct sys_context *c)
{
    struct device_bus *bus = c->runtime->devices;
    uint64_t op = c->regs.rdi;
    if (op == PACHA_DEVICE_ACCESS && !valid_access(&c->in.access))
        return INVALID;
    if (!bus)
        return IO;
    if (c->target == &bus->root)
        return root_call(c, bus);
    if (!(c->target->flags & SYS_MANAGED))
        return BAD_FD;
    struct device *d = (struct device *)c->target;
    struct device_slot *s = d->slot;
    if (d->retired)
        return CLOSED;
    /* 停止未確認でも廃止と遮断は再試行できる。開始の可否はdma_enableで判定する。 */
    if (op == PACHA_DEVICE_QUIESCE) {
        if (c->in.value.value == PACHA_RETIRE)
            return retire(bus, d, false);
        if (d->kind != DEVICE_IRQ || c->in.value.value != PACHA_IRQ_PAUSE)
            return INVALID;
        return device_pause(bus, d);
    }
    if (op == PACHA_DEVICE_ENABLE && d->kind == DEVICE_OWNER) {
        if (c->in.value.value > 1)
            return INVALID;
        return dma_enable(s, c->in.value.value != 0);
    }
    /* 同じIRQを共有する別のTaskが、ackで再開失敗を公開する場合がある。 */
    if (__atomic_load_n(&s->held, __ATOMIC_ACQUIRE) || dma_held(s))
        return IO;
    switch (d->kind) {
    case DEVICE_OWNER: return owner_call(c, s);
    case DEVICE_IRQ: return irq_call(c, d);
    case DEVICE_POOL: return op == PACHA_DEVICE_MAP ? create(c, s, DEVICE_MAP) : BAD_FD;
    default: return BAD_FD;
    }
}
