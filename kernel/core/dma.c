#include "entry_internal.h"
#include "vm_internal.h"

#ifdef __FRAMAC__
extern bool dma_load(const bool *, int);
extern void dma_store(bool *, bool, int);
#define __atomic_load_n dma_load
#define __atomic_store_n dma_store
#endif

/*@ assigns \nothing;
    ensures \result != 0 <==>
        (start <= end && bytes > 0 && start + bytes <= end);
*/
static bool dma_fits(uint64_t start, uint64_t bytes, uint64_t end)
{
    return bytes && start <= end && bytes <= end - start;
}

/*@ assigns \nothing;
    ensures \result != 0 <==>
      (direction >= 1 && direction <= 3 && (rights & R_DMA) != 0 &&
       ((direction & 1) == 0 || (rights & R_READ) != 0) &&
       ((direction & 2) == 0 || (rights & R_WRITE) != 0));
*/
static bool dma_permitted(uint64_t rights, uint64_t direction)
{
    return direction >= PACHA_TO_DEVICE && direction <= PACHA_BIDIRECTIONAL &&
           (rights & R_DMA) && (!(direction & PACHA_TO_DEVICE) || (rights & R_READ)) &&
           (!(direction & PACHA_FROM_DEVICE) || (rights & R_WRITE));
}

static int acquire_sources(struct sys_context *c, struct device *d, uint64_t *alignment)
{
    struct pacha_dma a = c->in.dma;
    if (!a.sources.count || a.direction < PACHA_TO_DEVICE || a.direction > PACHA_BIDIRECTIONAL)
        return INVALID;
    int error = sys_list(c, a.sources, c->sources, sizeof c->sources[0]);
    if (error)
        return error;
    struct dma_mapping *map = &d->mapping;
    map->direction = (enum pacha_direction)a.direction;
    for (unsigned i = 0; i < a.sources.count; ++i) {
        const struct capability *cap = sys_cap(c, c->sources[i]);
        if (!cap || cap->object->type != OBJ_MEMORY)
            return BAD_FD;
        if (!dma_permitted(cap->rights, a.direction))
            return DENIED;
        struct shared_memory *m = (struct shared_memory *)cap->object;
        if (m->pool != c->runtime->vm || !m->size || m->size % PAGE_SIZE)
            return INVALID;
        if (!dma_fits(d->range.bytes, m->size, DMA_BATCH_BYTES))
            return LIMIT;
        if (m->dma_alignment) {
            if (d->range.bytes % m->dma_alignment)
                return INVALID;
            if (*alignment < m->dma_alignment)
                *alignment = m->dma_alignment;
        }
        /* 貸出元への返却や最後のFDのcloseがpinの寿命を短縮しないようにする。 */
        error = object_get(&m->object);
        if (error)
            return error;
        map->memory[map->sources++] = m;
        d->range.bytes += m->size;
    }
    return OK;
}

static void release_sources(struct device *d)
{
    struct dma_mapping *map = &d->mapping;
    struct buddy *ram = d->runtime->vm->ram;
    while (map->count) {
        struct page_pin *pin = &map->pins[--map->count];
        if (page_unpin(ram, pin))
            __builtin_trap();
    }
    if (map->pins)
        kernel_free(ram, map->pins);
    while (map->sources)
        sys_put(d->runtime, &map->memory[--map->sources]->object);
}

static int pin_sources(struct device *d)
{
    struct dma_mapping *map = &d->mapping;
    bool write = map->direction & PACHA_FROM_DEVICE;
    void *pins;
    int error = kernel_alloc(d->runtime->vm->ram, d->object.owner,
                             d->range.bytes / PAGE_SIZE * sizeof *map->pins, &pins);
    if (error)
        return error;
    map->pins = pins;
    for (unsigned i = 0; i < map->sources; ++i) {
        struct shared_memory *m = map->memory[i];
        struct memory_record *r = m->records;
        for (uint64_t off = 0; off < m->size; off += PAGE_SIZE, r = r->next) {
            /* pagerへの要求やページ生成はCPU側に任せる。穴のある列を詰めて公開しない。 */
            if (!r || r->offset != off)
                return AGAIN;
            if (r->lent || (write && r->writeback))
                return BUSY;
            error = page_pin_dma(r->page, write, &map->pins[map->count]);
            if (error)
                return error;
            ++map->count;
        }
    }
    /* 以後は失敗しない。書込み可能な期間はwritebackを禁止し、解除後も変更を残す。 */
    if (write)
        for (unsigned i = 0; i < map->sources; ++i)
            for (struct memory_record *r = map->memory[i]->records; r; r = r->next)
                r->dirty = true;
    return OK;
}

static int insert_mapping(struct device *d, uint64_t alignment)
{
    struct dma_domain *domain = &d->slot->pool->domain;
    struct device **link = &domain->maps;
    uint64_t base = DMA_BASE;
    /* 未完了の撤去も列に残す。装置が旧変換を使える間は同じIOVAを割り当てない。 */
    for (;;) {
        uint64_t end = *link ? (*link)->range.address : DMA_BASE + domain->limit;
        if (dma_fits(base, d->range.bytes, end))
            break;
        if (!*link)
            return NO_MEMORY;
        base = (*link)->range.address + (*link)->range.bytes;
        base = (base + alignment - 1) & ~(alignment - 1);
        link = &(*link)->mapping.next;
    }
    int error = pin_sources(d);
    if (error)
        return error;
    d->range.address = base;
    d->mapping.next = *link;
    *link = d;
    return OK;
}

int dma_attach(struct sys_context *c, struct device *d)
{
    struct device_slot *s = d->slot;
    if (!s->dma)
        return DENIED;
    if (d->kind == DEVICE_POOL) {
        uint64_t limit = c->in.alloc.amount;
        if (!limit || limit % PAGE_SIZE)
            return INVALID;
        if (limit > DMA_LIMIT)
            return LIMIT;
        if (s->pool)
            return BUSY;
        int error = kernel_alloc(sys_ram(c), d->object.owner, s->dma->bytes(s, limit), &d->domain.tables);
        if (error)
            return error;
        d->domain.limit = limit;
        s->pool = d;
        return OK;
    }
    if (s->pool->domain.state != DMA_OFF)
        return BUSY;
    uint64_t alignment = PAGE_SIZE;
    int error = acquire_sources(c, d, &alignment);
    if (!error)
        error = insert_mapping(d, alignment);
    if (error)
        release_sources(d);
    return error;
}

bool dma_held(const struct device_slot *s)
{
    return s->pool && s->pool->domain.state == DMA_HELD;
}

/*@ assigns \nothing;
    ensures \result != 0 <==> (expected > 0 && expected == completed);
*/
static bool dma_confirmed(uint64_t expected, uint64_t completed)
{
    return expected && expected == completed;
}

static void request_retry(struct device_slot *s)
{
    struct device_bus *bus = s->pool->runtime->devices;
    __atomic_store_n(&bus->dma_pending, true, __ATOMIC_RELEASE);
    if (s->dma->retry)
        s->dma->retry();
}

/* 開始途中のcloseでも遮断には別の番号が要る。最後の番号を開始で使い切らず、
 * 必ず一組を同時に予約する。操作番号は全装置で共有し、巻戻しを許さない。 */
/*@ requires \valid(counter) && \valid(d) && \separated(counter, d);
    assigns *counter, d->start_id, d->stop_id;
    ensures \result == LIMIT <==> \old(*counter) > UINT64_MAX - 2;
    ensures \result == LIMIT ==> *counter == \old(*counter) &&
        d->start_id == \old(d->start_id) && d->stop_id == \old(d->stop_id);
    ensures \result != LIMIT ==> \result == OK && d->start_id == \old(*counter) + 1 &&
        d->stop_id == \old(*counter) + 2 && *counter == d->stop_id;
*/
static int dma_reserve(uint64_t *counter, struct dma_domain *d)
{
    if (*counter > UINT64_MAX - 2)
        return LIMIT;
    d->start_id = ++*counter;
    d->stop_id = ++*counter;
    return OK;
}

static int switch_domain(struct device_slot *s, bool enable)
{
    struct dma_domain *d = &s->pool->domain;
    uint64_t id = enable ? d->start_id : d->stop_id;
    uint64_t done = 0;
    int error = s->dma->switch_table(s, enable ? d : NULL, id, &done);
    if (error)
        return error;
    /* 別世代の完了では装置を再開できず、古い写像のpinも外せない。 */
    if (!dma_confirmed(id, done))
        return AGAIN;
    return s->dma->master(s, enable);
}

static int stop_domain(struct device_slot *s)
{
    if (!s->pool || s->pool->domain.state == DMA_OFF)
        return OK;
    struct dma_domain *d = &s->pool->domain;
    struct sys_runtime *rt = s->pool->runtime;
    /* 一度失敗した装置は、再試行中も停止を確認するまで他の操作に公開しない。 */
    if (d->state != DMA_HELD)
        d->state = DMA_STOPPING;
    int error = switch_domain(s, false);
    if (!error) {
        d->state = DMA_OFF;
        /* 停止待ちの間に最後のFDが閉じた写像を、次の開始まで残さない。 */
        rt->collect = true;
        return OK;
    }
    if (error != AGAIN) {
        d->state = DMA_HELD;
        /* 不確かな応答は次の遮断と区別する。番号枯渇時は同じ遮断だけを継続する。 */
        if (generation_next(&rt->devices->operation) == OK)
            d->stop_id = rt->devices->operation;
    }
    request_retry(s);
    return error;
}

int dma_enable(struct device_slot *s, bool enable)
{
    if (!s->dma)
        return DENIED;
    if (!enable)
        return stop_domain(s);
    if (s->held || dma_held(s))
        return IO;
    if (!s->pool || !s->pool->domain.maps)
        return INVALID;
    struct dma_domain *d = &s->pool->domain;
    if (d->state == DMA_ON)
        return OK;
    if (d->state == DMA_STOPPING)
        return BUSY;
    if (d->state == DMA_OFF) {
        int error = dma_reserve(&s->pool->runtime->devices->operation, d);
        if (error)
            return error;
        d->state = DMA_STARTING;
    }
    int error = switch_domain(s, true);
    if (!error) {
        d->state = DMA_ON;
    } else if (error != AGAIN) {
        /* 開始の続行は呼出元に限る。失敗したらカーネルが遮断を引き継ぐ。 */
        d->state = DMA_HELD;
        request_retry(s);
    }
    return error;
}

int dma_detach(struct device *d, bool last)
{
    struct device_slot *s = d->slot;
    struct dma_domain *domain = &s->pool->domain;
    /* 生存リストの走査中に失敗した停止を再発行し続けない。次の確認はdma_serviceが行う。 */
    if (last && (domain->state == DMA_STOPPING || domain->state == DMA_HELD))
        return BUSY;
    int error = stop_domain(s);
    if (error)
        return error;
    if (d->kind == DEVICE_POOL) {
        kernel_free(d->runtime->vm->ram, domain->tables);
        s->pool = NULL;
    } else {
        struct device **link = &domain->maps;
        while (*link != d)
            link = &(*link)->mapping.next;
        *link = d->mapping.next;
        release_sources(d);
    }
    return OK;
}

bool dma_pending(const struct sys_runtime *rt)
{
    return rt->devices && __atomic_load_n(&rt->devices->dma_pending, __ATOMIC_ACQUIRE);
}

void dma_service(struct sys_runtime *rt)
{
    struct device_bus *bus = rt->devices;
    __atomic_store_n(&bus->dma_pending, false, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < bus->count; ++i) {
        struct device_slot *s = bus->slots[i];
        if (s->pool && (dma_held(s) || s->pool->domain.state == DMA_STOPPING))
            stop_domain(s);
    }
    sys_collect(rt);
}
