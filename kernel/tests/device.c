#include "memory_test.h"
#include "entry_internal.h"
#include "vm_internal.h"
#include <pthread.h>

/* ハードウェアの失敗位置だけを差し替える。FD、課金、IPC、ページ表は本体を通す。 */
static struct device_slot slot = {
    .info = {.id = 7, .kind = PACHA_PCI, .bytes = 256},
    .bars = {
        {.kind = PACHA_MMIO_BAR, .start = 0x80000000, .bytes = 0x400000},
        {.kind = PACHA_IO_BAR, .start = 0x2000, .bytes = 16},
    },
    .table = {0x80200008, 32}, .pending = {0x80300ff8, 8},
    .modes = PACHA_INTX | PACHA_MSIX, .entries = 2,
};
static struct device_slot keyboard = {
    .info = {.id = UINT64_C(1) << 32, .kind = PACHA_I8042},
    .bars = {
        {.kind = PACHA_IO_BAR, .start = 0x60, .bytes = 1},
        {.kind = PACHA_IO_BAR, .start = 0x64, .bytes = 1},
    },
};
static int claim_error, release_error, route_error, mask_error, resume_error;
static bool draining;
static unsigned claimed, released, accessed, masked, resumed;
static struct sys_context *caller;
static union sys_record result;

static int acquire(struct device_slot *s)
{
    if (s == &keyboard) {
        assert(!s->owner);
        return OK;
    }
    assert(s == &slot && !s->owner);
    ++claimed;
    return claim_error;
}

static int release(struct device_slot *s)
{
    if (s == &keyboard) {
        assert(s->owner && !s->owner->children);
        return OK;
    }
    assert(s == &slot && !s->irq && s->owner && !s->owner->children);
    ++released;
    return release_error;
}

static int access_device(struct device_slot *s, const struct pacha_access *a, uint64_t *out)
{
    if (s == &keyboard) {
        assert(s->owner && !a->write && a->width == 1 && a->space == PACHA_PORT_IO);
        assert(a->offset == 0x60 || a->offset == 0x64);
        *out = a->offset;
        return OK;
    }
    assert(s == &slot && s->owner);
    ++accessed;
    *out = a->offset;
    return OK;
}

static bool drained(struct device_slot *s)
{
    assert(s == &slot);
    return !draining;
}

static int route(struct device_slot *s, uint64_t line)
{
    assert(s->irq && s->irq->endpoint && s->irq->line == line);
    return route_error;
}

static int mask(struct device_slot *s, uint64_t line)
{
    assert(s == &slot && s->irq->line == line);
    ++masked;
    return mask_error;
}

static int resume(struct device_slot *s)
{
    assert(s == &slot);
    ++resumed;
    return resume_error;
}

static const struct device_ops ops = {acquire, release, access_device, drained, route, mask, resume};
static struct device_bus bus = {.slots = {&slot}, .count = 1, .ops = &ops};

static int64_t call(unsigned group, unsigned op, int fd, const void *in)
{
    const struct sys_spec *spec = sys_spec(group, op);
    struct address_space *space = sys_space(caller);
    if (in) {
        struct user_span pin = {0};
        assert(user_pin(space, BASE, spec->input, true, &pin) == OK);
        user_write(&pin, in, spec->input);
        user_unpin(&pin);
    }
    struct pacha_regs r = {group, op, fd, in ? BASE : 0, spec->input,
                           spec->output ? BASE + P : 0, spec->output};
    int64_t rc = pacha_syscall(caller, &r);
    if (rc >= 0 && spec->output)
        assert(user_read(space, BASE + P, &result, spec->output) == OK);
    return rc;
}

static int64_t device(unsigned op, int fd, const void *in)
{
    return call(PACHA_SYS_DEVICE, op, fd, in);
}

static void close_fd(int fd)
{
    assert(call(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL) == OK);
}

static int claim(void)
{
    struct pacha_alloc a = {{-1, 0, R_CONFIG | R_MAP | R_INSPECT | R_IRQ | R_DUP}, 7};
    return device(PACHA_DEVICE_CLAIM, 2, &a);
}

static void permissions(void)
{
    struct pacha_cursor cursor = {PACHA_PCI, 0};
    assert(device(PACHA_DEVICE_LIST, 2, &cursor) == OK && result.resource.id == 7);
    cursor.cursor = UINT64_MAX;
    assert(device(PACHA_DEVICE_LIST, 2, &cursor) == INVALID);
    struct pacha_alloc a = {{-1, 0, R_CLAIM}, 7};
    assert(device(PACHA_DEVICE_CLAIM, 2, &a) == DENIED);
    a.create.rights = R_DMA;
    assert(device(PACHA_DEVICE_CLAIM, 2, &a) == DENIED);
    a.create.rights = R_INSPECT;
    a.amount = UINT64_MAX;
    assert(device(PACHA_DEVICE_CLAIM, 2, &a) == INVALID);
    uint64_t limit = owner.limit.bytes;
    owner.limit.bytes = owner.used.bytes;
    assert(claim() == QUOTA && !claimed && !slot.owner);
    owner.limit.bytes = limit;
    uint64_t used = owner.used.bytes;
    claim_error = IO;
    assert(claim() == IO && !slot.owner && owner.used.bytes == used);
    claim_error = OK;
    int fd = claim();
    assert(fd == 3 && claim() == BUSY && claimed == 2);
    struct pacha_dup dup = {4, 0, R_INSPECT};
    assert(call(PACHA_SYS_FD, PACHA_FD_DUP, fd, &dup) == 4);
    struct pacha_access a1 = {4, 7, PACHA_PCI_CONFIG, 2, 1, 0};
    assert(device(PACHA_DEVICE_ACCESS, fd, &a1) == DENIED);
    a1.write = 0;
    assert(device(PACHA_DEVICE_ACCESS, 4, &a1) == DENIED);
    a1.offset = 256;
    assert(device(PACHA_DEVICE_ACCESS, fd, &a1) == DENIED);
    a1 = (struct pacha_access){0x200e, 0, PACHA_PORT_IO, 4, 0, 0};
    assert(device(PACHA_DEVICE_ACCESS, fd, &a1) == INVALID);
    a1.offset = UINT64_MAX - 3;
    assert(device(PACHA_DEVICE_ACCESS, fd, &a1) == DENIED && !accessed);
    a1.offset = 0x200c;
    assert(device(PACHA_DEVICE_ACCESS, fd, &a1) == OK && result.value.value == 0x200c && accessed == 1);
    assert(device(PACHA_DEVICE_QUIESCE, fd, &(uint64_t){1}) == OK && released == 1);
    close_fd(fd);
    fd = claim();
    assert(fd == 3 && device(PACHA_DEVICE_INSPECT, 4, &(uint64_t){0}) == CLOSED);
    close_fd(4);
    assert(slot.owner && released == 1);
    close_fd(fd);
    assert(!slot.owner && released == 2 && owner.used.bytes == used);
}

/* FADTが8042を報告しない環境でも、委譲可能なポートと操作を固定して検査する。 */
static void keyboard_ports(void)
{
    struct pacha_cursor cursor = {PACHA_I8042, 0};
    assert(device(PACHA_DEVICE_LIST, 2, &cursor) == AGAIN);
    bus.keyboard = &keyboard;
    assert(device(PACHA_DEVICE_LIST, 2, &cursor) == OK && result.resource.id == keyboard.info.id);
    struct pacha_alloc request = {{-1, 0, R_CONFIG}, keyboard.info.id};
    int fd = device(PACHA_DEVICE_CLAIM, 2, &request);
    assert(fd == 3 && device(PACHA_DEVICE_CLAIM, 2, &request) == BUSY);
    struct pacha_access a = {0x60, 0, PACHA_PORT_IO, 1, 0, 0};
    assert(device(PACHA_DEVICE_ACCESS, fd, &a) == OK && result.value.value == 0x60);
    a.offset = 0x61;
    assert(device(PACHA_DEVICE_ACCESS, fd, &a) == DENIED);
    a.offset = 0x64;
    assert(device(PACHA_DEVICE_ACCESS, fd, &a) == OK && result.value.value == 0x64);
    a.write = 1;
    assert(device(PACHA_DEVICE_ACCESS, fd, &a) == DENIED);
    a = (struct pacha_access){0x64, 0, PACHA_PORT_IO, 2, 0, 0};
    assert(device(PACHA_DEVICE_ACCESS, fd, &a) == DENIED);
    a = (struct pacha_access){0, 0, PACHA_PCI_CONFIG, 1, 0, 0};
    assert(device(PACHA_DEVICE_ACCESS, fd, &a) == DENIED);
    close_fd(fd);
    assert(!keyboard.owner);
    bus.keyboard = NULL;
}

static void mmio(void)
{
    int fd = claim();
    struct pacha_mmio a = {{-1, 0, R_READ | R_WRITE}, {0x80200000, P}, PACHA_UC};
    assert(device(PACHA_DEVICE_MMIO, fd, &a) == DENIED);
    a.range.address = 0x80300000;
    assert(device(PACHA_DEVICE_MMIO, fd, &a) == DENIED);
    a.range.address = UINT64_MAX - P + 1;
    assert(device(PACHA_DEVICE_MMIO, fd, &a) == INVALID);
    a.range.address = 0x80000000;
    a.attributes = 1;
    assert(device(PACHA_DEVICE_MMIO, fd, &a) == DENIED);
    a.attributes = PACHA_UC;
    a.range.bytes = 0x200000;
    int view = device(PACHA_DEVICE_MMIO, fd, &a);
    assert(view >= 0 && device(PACHA_DEVICE_QUIESCE, fd, &(uint64_t){1}) == BUSY);
    struct address_space *s = sys_space(caller);
    struct capability cap = *sys_cap(caller, view);
    struct vm_region r = {.address = 0x4000000, .length = 0x200000, .offset = P,
                          .protection = RW, .ceiling = RW, .source = &cap};
    uint64_t va, pa, request;
    assert(space_map(s, &r, 1, &va) == INVALID);
    r.offset = 0;
    r.private = true;
    assert(space_map(s, &r, 1, &va) == DENIED);
    r.private = false;
    cap.rights = R_READ;
    assert(space_map(s, &r, 1, &va) == DENIED);
    cap.rights |= R_WRITE;
    assert(space_map(s, &r, 1, &va) == OK);
    close_fd(view);
    close_fd(fd);
    /* 元FDも親FDも閉じ、圧縮領域の末尾で初めてフォルトさせる。 */
    assert(claim() == BUSY);
    uint64_t last = va + r.length - 1;
    assert(space_fault(s, last, RW, &request) == OK);
    assert(space_translate(s, last, RW, &pa) == OK && pa == 0x801fffff);
    assert(space_translate(s, last, VM_EXEC, &pa) == DENIED);
    assert((x86_mmio_pte(pa & ~(P - 1), RW) & (UINT64_C(1) << 63 | 0x1f)) ==
           (UINT64_C(1) << 63 | 0x1f));
    assert(!x86_mmio_pte(0x80000000, VM_READ | VM_EXEC) && !x86_mmio_pte(0x80000000, 0));
    assert(space_protect(s, va, P, VM_READ | VM_EXEC) == DENIED);
    assert(space_regenerate(s, va, P) == INVALID);
    assert(space_protect(s, va, P, VM_READ) == OK);
    assert(space_fault(s, va, VM_WRITE, &request) == DENIED);
    struct user_span span = {0};
    assert(user_pin(s, va, 1, false, &span) == FAULT && !span.count);
    struct address_space child;
    assert(space_create(&child, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_clone(s, &child) == DENIED && space_destroy(&child) == OK);
    assert(space_move(s, va, va + r.length, P) == OK);
    assert(space_unmap(s, va + P, r.length - P) == OK && claim() == BUSY);
    assert(space_unmap(s, va + r.length, P) == OK);
    sys_collect(caller->runtime);
    assert(!slot.owner);
}

enum { RAISES = 20000 };
static void *interrupts(void *arg)
{
    for (unsigned i = 0; i < RAISES; ++i)
        device_raise(arg, 0);
    return NULL;
}

static void irq(void)
{
    int fd = claim();
    struct pacha_alloc a = {{-1, 0, R_WAIT | R_CONFIG}, PACHA_MSI};
    assert(device(PACHA_DEVICE_IRQ, fd, &a) == DENIED);
    a.amount = PACHA_MSIX_ENTRY(2);
    assert(device(PACHA_DEVICE_IRQ, fd, &a) == INVALID);
    a.amount = PACHA_INTX;
    int line = device(PACHA_DEVICE_IRQ, fd, &a);
    assert(line >= 0 && device(PACHA_DEVICE_IRQ, fd, &a) == BUSY);
    a = (struct pacha_alloc){{-1, 0, R_SEND | R_WAIT}, 1};
    int ep = call(PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1, &a);
    assert(ep >= 0);
    struct pacha_route r = {ep, 0, 8};
    struct endpoint *e = (struct endpoint *)sys_cap(caller, ep)->object;
    route_error = IO;
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == IO && !e->observers && !slot.count);
    route_error = OK;
    draining = true;
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == AGAIN && !e->observers);
    draining = false;
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == OK);
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == BUSY && e->observers == 1);
    device_raise(&bus, 0);
    device_raise(&bus, 0);
    device_deliver(&bus);
    assert(e->pending == 8);
    struct pacha_take take = {8, 0};
    assert(call(PACHA_SYS_IPC, PACHA_IPC_TAKE, ep, &take) == OK && result.value.value == 8);
    assert(device(PACHA_DEVICE_ACK, line, &(uint64_t){3}) == INVALID);
    assert(device(PACHA_DEVICE_ACK, line, &(uint64_t){1}) == 1 && !resumed);
    assert(device(PACHA_DEVICE_ACK, line, &(uint64_t){1}) == 0 && resumed == 1);
    /* 配送前に停止し、旧世代の保留ビットを新しい端点に渡さない。 */
    device_raise(&bus, 0);
    assert(device(PACHA_DEVICE_QUIESCE, line, &(uint64_t){0}) == OK && !e->observers);
    device_raise(&bus, 0);
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == OK);
    device_deliver(&bus);
    assert(!e->pending && device(PACHA_DEVICE_ACK, line, &(uint64_t){0}) == 0);
    slot.count |= UINT32_MAX;
    device_raise(&bus, 0);
    device_deliver(&bus);
    assert(masked == 2 && device(PACHA_DEVICE_ACK, line, &(uint64_t){0}) == LIMIT);
    assert(device(PACHA_DEVICE_QUIESCE, line, &(uint64_t){0}) == OK);
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == OK);
    close_fd(ep);
    assert(!slot.irq->endpoint && !slot.count);
    assert(device(PACHA_DEVICE_ACK, line, &(uint64_t){0}) == CLOSED);
    close_fd(line);
    a = (struct pacha_alloc){{-1, 0, R_SEND | R_WAIT}, 1};
    ep = call(PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1, &a);
    a = (struct pacha_alloc){{-1, 0, R_WAIT | R_CONFIG}, PACHA_MSIX_ENTRY(1)};
    line = device(PACHA_DEVICE_IRQ, fd, &a);
    r.endpoint = ep;
    assert(line >= 0 && device(PACHA_DEVICE_ROUTE, line, &r) == OK);
    /* 前半はFDへの参照を持たない。件数の読取り・確認の間に発生した分を失わず、
     * 最後のcloseと交差しても解放した端点への配送を残さない。 */
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, interrupts, &bus));
    int64_t total = 0;
    for (unsigned i = 0; i < 1000; ++i) {
        int64_t seen = device_ack(&bus, slot.irq, 0);
        assert(seen >= 0 && device_ack(&bus, slot.irq, seen) >= 0);
        total += seen;
    }
    assert(!pthread_join(worker, NULL));
    assert(total + device_ack(&bus, slot.irq, 0) == RAISES);
    assert(!pthread_create(&worker, NULL, interrupts, &bus));
    close_fd(line);
    close_fd(ep);
    close_fd(fd);
    assert(!pthread_join(worker, NULL));
    device_deliver(&bus);
    assert(!slot.count && !slot.irq && !slot.owner);
}

static void failed_irq(bool reopen)
{
    int fd = claim();
    struct pacha_alloc a = {{-1, 0, R_CONFIG | R_WAIT}, PACHA_INTX};
    int line = device(PACHA_DEVICE_IRQ, fd, &a);
    a = (struct pacha_alloc){{-1, 0, R_SEND | R_WAIT}, 1};
    int ep = call(PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1, &a);
    struct pacha_route r = {ep, 0, 8};
    assert(device(PACHA_DEVICE_ROUTE, line, &r) == OK);
    if (reopen) {
        device_raise(&bus, 0);
        resume_error = IO;
        assert(device(PACHA_DEVICE_ACK, line, &(uint64_t){1}) == IO);
        resume_error = OK;
    } else {
        mask_error = IO;
        assert(device(PACHA_DEVICE_QUIESCE, line, &(uint64_t){0}) == IO);
        mask_error = OK;
    }
    assert(slot.held && device(PACHA_DEVICE_ROUTE, line, &r) == IO);
    close_fd(fd);
    close_fd(ep);
    close_fd(line);
    device_deliver(&bus);
    assert(!slot.owner && !slot.irq && !slot.count && claim() == IO);
    /* 次の故障注入用に疑似デバイスだけを初期状態へ戻す。 */
    slot.held = false;
}

static bool active, delayed;
static uint64_t submitted, stale;
static int switch_error, master_error;

static size_t table_bytes(const struct device_slot *s, uint64_t limit)
{
    assert(s == &slot && limit == 8 * P);
    return P;
}

static int switch_table(struct device_slot *s, const struct dma_domain *domain,
                        uint64_t operation, uint64_t *done)
{
    assert(s == &slot && operation >= submitted);
    assert(!domain || (domain == &s->pool->domain && domain->maps && domain->tables));
    if (!domain || domain->state != DMA_ON)
        active = false;
    else
        assert(active && domain->update_id == operation);
    submitted = operation;
    *done = delayed ? stale : operation;
    return switch_error;
}

static int master(struct device_slot *s, bool enabled)
{
    assert(s == &slot && !delayed);
    assert(submitted == (enabled ? s->pool->domain.start_id : s->pool->domain.stop_id));
    active = enabled;
    return master_error;
}

static const struct dma_ops dma = {
    .window_bytes = 19 * P,
    .bytes = table_bytes,
    .switch_table = switch_table,
    .master = master,
};

static int dma_ranges(int fd, unsigned direction, const struct pacha_dma_source *sources,
                      unsigned count, uint64_t iova)
{
    struct pacha_dma a = {{-1, 0, R_CONFIG | R_DUP}, {BASE + 2 * P, count}, direction, iova};
    struct user_span span = {0};
    size_t bytes = count * sizeof *sources;
    assert(user_pin(sys_space(caller), a.sources.address, bytes, true, &span) == OK);
    user_write(&span, sources, bytes);
    user_unpin(&span);
    int rc = device(PACHA_DEVICE_MAP, fd, &a);
    return rc ? rc : result.dma_result.fd;
}

static int dma_map(int fd, unsigned direction, const int32_t *fds, unsigned count)
{
    struct pacha_dma_source sources[PACHA_BATCH];
    assert(count <= PACHA_BATCH);
    for (unsigned i = 0; i < count; ++i)
        sources[i] = (struct pacha_dma_source){fds[i], 2, 0};
    return dma_ranges(fd, direction, sources, count, 0);
}

static int dma_owner(void)
{
    struct pacha_alloc a = {{-1, 0, R_DMA | R_CONFIG | R_INSPECT}, 7};
    int fd = device(PACHA_DEVICE_CLAIM, 2, &a);
    assert(fd >= 0 && device(PACHA_DEVICE_INSPECT, fd, &(uint64_t){PACHA_DMA_INFO}) == OK);
    assert(result.resource.bytes == dma.window_bytes && result.resource.attributes == DMA_BATCH_BYTES);
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == INVALID);
    return fd;
}

static int dma_pool(int fd)
{
    struct pacha_alloc a = {{-1, 0, R_DMA | R_CONFIG}, UINT64_MAX};
    assert(device(PACHA_DEVICE_POOL, fd, &a) == INVALID);
    a.amount = dma.window_bytes + P;
    assert(device(PACHA_DEVICE_POOL, fd, &a) == LIMIT);
    a.amount = 8 * P;
    int pool = device(PACHA_DEVICE_POOL, fd, &a);
    assert(pool >= 0 && device(PACHA_DEVICE_POOL, fd, &a) == BUSY);
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == INVALID);
    return pool;
}

static int32_t aligned_buffer(int fd)
{
    struct pacha_buffer b = {{{-1, 0, R_READ | R_WRITE | R_DMA | R_DUP}, 2 * P}, 3 * P};
    assert(device(PACHA_DEVICE_BUFFER, fd, &b) == INVALID);
    b.alignment = 4 * P;
    struct budget before = owner.used;
    uint64_t limit = owner.limit.pages;
    owner.limit.pages = owner.used.pages + 1;
    assert(device(PACHA_DEVICE_BUFFER, fd, &b) == QUOTA);
    assert(owner.used.pages == before.pages && owner.used.bytes == before.bytes);
    owner.limit.pages = limit;
    int32_t buf = device(PACHA_DEVICE_BUFFER, fd, &b);
    assert(buf >= 0 && owner.used.pages == before.pages + 2);
    return buf;
}

static int map_read_only(int pool, int32_t buf)
{
    struct shared_memory *m = (struct shared_memory *)sys_cap(caller, buf)->object;
    struct frame *first = m->records->page;
    assert(!*(uint64_t *)frame_data(&ram, first));
    struct pacha_dup dup = {12, 0, R_READ | R_WRITE};
    int32_t copy = call(PACHA_SYS_FD, PACHA_FD_DUP, buf, &dup);
    assert(copy == 12 && dma_map(pool, PACHA_TO_DEVICE, &copy, 1) == DENIED);
    close_fd(copy);
    dup.rights = R_DMA | R_READ;
    assert(call(PACHA_SYS_FD, PACHA_FD_DUP, buf, &dup) == copy);
    assert(dma_map(pool, PACHA_FROM_DEVICE, &copy, 1) == DENIED);
    assert(dma_map(pool, PACHA_BIDIRECTIONAL, &copy, 1) == DENIED);
    assert(dma_map(pool, 4, &buf, 1) == INVALID);
    assert(dma_map(pool, PACHA_TO_DEVICE, (int32_t[]){buf, -1}, 2) == BAD_FD);
    assert(dma_map(pool, PACHA_TO_DEVICE, (int32_t[]){buf, buf}, 2) == INVALID);
    assert(!page_pinned(first) && slot.pool->children == 1);
    int mapping = dma_map(pool, PACHA_TO_DEVICE, &copy, 1);
    assert(mapping >= 0 && result.dma_result.iova == DMA_BASE + 4 * P);
    close_fd(copy);
    assert(dma_map(pool, PACHA_TO_DEVICE, &buf, 1) == NO_MEMORY);
    return mapping;
}

static int map_shared(int pool, int32_t fd)
{
    /* 途中の穴と書戻し中のページのどちらでも、先頭の固定とDirtyを巻き戻す。 */
    struct shared_memory *m = (struct shared_memory *)sys_cap(caller, fd)->object;
    struct memory_record *first, *last;
    uint64_t request;
    assert(memory_fault(m, 0, &first, &request) == OK);
    assert(dma_map(pool, PACHA_FROM_DEVICE, &fd, 1) == AGAIN);
    assert(!page_pinned(first->page) && !first->dirty);
    assert(memory_fault(m, P, &last, &request) == OK);
    last->writeback = 55;
    assert(dma_map(pool, PACHA_FROM_DEVICE, &fd, 1) == BUSY);
    assert(!page_pinned(first->page) && !first->dirty);
    last->writeback = 0;
    struct pacha_dma_source one = {fd, 1, P};
    uint64_t at = DMA_BASE + 7 * P;
    assert(dma_ranges(pool, PACHA_FROM_DEVICE, &one, 1, at + 1) == INVALID);
    assert(dma_ranges(pool, PACHA_FROM_DEVICE, &one, 1, at + P) == INVALID);
    one.offset = UINT64_MAX - P + 1;
    assert(dma_ranges(pool, PACHA_FROM_DEVICE, &one, 1, at) == INVALID);
    one.offset = P;
    int part = dma_ranges(pool, PACHA_FROM_DEVICE, &one, 1, at);
    assert(part >= 0 && result.dma_result.iova == at);
    assert(!page_pinned(first->page) && !first->dirty && page_pinned(last->page) && last->dirty);
    assert(dma_ranges(pool, PACHA_FROM_DEVICE, &one, 1, at) == BUSY);
    close_fd(part);
    assert(!page_pinned(last->page));
    int mapping = dma_map(pool, PACHA_FROM_DEVICE, &fd, 1);
    assert(mapping >= 0 && result.dma_result.iova == DMA_BASE && first->dirty && last->dirty);
    assert(memory_discard(m, 0, P) == BUSY && memory_resize(m, 0) == BUSY);
    return mapping;
}

static void cpu_unmap_during_dma(const struct capability *cap)
{
    struct frame *first = ((struct shared_memory *)cap->object)->records->page;
    assert(first->readers == 1 && !first->writers && first->dma_pins == 1);
    uint64_t va;
    struct vm_region region = {.address = 0x4000000, .length = P, .ceiling = RW,
                               .protection = RW, .source = cap};
    struct user_span pin = {0};
    struct address_space *space = sys_space(caller);
    assert(space_map(space, &region, 1, &va) == OK);
    assert(user_pin(space, va, 1, false, &pin) == OK);
    assert(space_unmap(space, va, P) == BUSY);
    user_unpin(&pin);
    assert(space_unmap(space, va, P) == OK && page_pinned(first));
}

static void stop_with_stale_completion(int fd, int mapping, int shared)
{
    struct shared_memory *m = (struct shared_memory *)sys_cap(caller, shared)->object;
    struct frame *page = m->records->page;
    delayed = true;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){0}) == AGAIN && !active);
    assert(submitted != stale && device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == BUSY);
    close_fd(mapping);
    assert(page_pinned(page) && dma_pending(caller->runtime));
    dma_service(caller->runtime);
    assert(page_pinned(page));
    delayed = false;
    dma_service(caller->runtime);
    assert(!page_pinned(page) && memory_resize(m, 0) == OK);
}

static void recover_after_close(int fd, int pool, int mapping, struct frame *page)
{
    /* 起動時の読戻し失敗と、最後のFDを閉じた後の停止失敗を別に注入する。 */
    master_error = IO;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == IO && dma_held(&slot));
    master_error = OK;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){0}) == OK);
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == OK && active);
    switch_error = IO;
    assert(device(PACHA_DEVICE_QUIESCE, mapping, &(uint64_t){PACHA_RETIRE}) == IO);
    struct budget held = owner.used;
    close_fd(mapping);
    close_fd(pool);
    close_fd(fd);
    assert(dma_held(&slot) && claim() == IO);
    assert(owner.used.pages == held.pages && owner.used.bytes == held.bytes);
    assert(page->dma_pins == 1 && slot.pool->domain.maps->range.address == DMA_BASE + 4 * P);
    stale = submitted;
    switch_error = OK;
    delayed = true;
    dma_service(caller->runtime);
    assert(submitted != stale && slot.pool && slot.owner && page_pinned(page));
    assert(dma_held(&slot) && claim() == IO);
    delayed = false;
    dma_service(caller->runtime);
    assert(!slot.pool && !slot.owner && !dma_pending(caller->runtime));
}

static void dma_lifetime(void)
{
    struct budget before = owner.used;
    int fd = dma_owner();
    int pool = dma_pool(fd);
    struct pacha_alloc a = {{-1, 0, R_DMA | R_READ | R_WRITE | R_RESIZE | R_DISCARD}, 2 * P};
    int32_t shared = call(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, -1, &a);
    assert(shared >= 0);
    int rx = map_shared(pool, shared);
    int32_t buf = aligned_buffer(fd);
    int tx = map_read_only(pool, buf);
    assert(device(PACHA_DEVICE_QUIESCE, pool, &(uint64_t){PACHA_RETIRE}) == BUSY);
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){2}) == INVALID);
    delayed = true;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == AGAIN && !active);
    stale = submitted;
    delayed = false;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == OK && active);
    /* 別の要求が残ったまま追加・撤去する。古い完了でIOVAを再利用しない。 */
    int extra = dma_map(pool, PACHA_TO_DEVICE, &shared, 1);
    assert(extra >= 0 && active);
    stale = submitted;
    delayed = true;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == AGAIN && active);
    delayed = false;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == OK && active);
    stale = submitted;
    delayed = true;
    assert(device(PACHA_DEVICE_QUIESCE, extra, &(uint64_t){PACHA_RETIRE}) == AGAIN && active);
    assert(dma_map(pool, PACHA_TO_DEVICE, &shared, 1) == BUSY);
    delayed = false;
    assert(device(PACHA_DEVICE_QUIESCE, extra, &(uint64_t){PACHA_RETIRE}) == OK && active);
    close_fd(extra);
    const struct capability *cap = sys_cap(caller, buf);
    struct frame *page = ((struct shared_memory *)cap->object)->records->page;
    cpu_unmap_during_dma(cap);
    stop_with_stale_completion(fd, rx, shared);
    close_fd(shared);
    close_fd(buf);
    assert(owner.used.pages == before.pages + 2);
    recover_after_close(fd, pool, tx, page);
    assert(owner.used.pages == before.pages && !owner.pending.bytes && !owner.pending.pages);
}

static void last_operation(void)
{
    int fd = dma_owner();
    int pool = dma_pool(fd);
    int32_t buf = aligned_buffer(fd);
    int mapping = dma_map(pool, PACHA_TO_DEVICE, &buf, 1);
    assert(mapping >= 0);
    bus.operation = UINT64_MAX - 2;
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == OK && submitted == UINT64_MAX - 1);
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){0}) == OK && submitted == UINT64_MAX);
    assert(device(PACHA_DEVICE_ENABLE, fd, &(uint64_t){1}) == LIMIT && !active);
    assert(bus.operation == UINT64_MAX && slot.pool->domain.state == DMA_OFF);
    close_fd(mapping);
    close_fd(buf);
    close_fd(pool);
    close_fd(fd);
}

void test_devices(struct sys_context *c)
{
    caller = c;
    assert(device_install(c->runtime, &bus, sys_files(c), 2) == OK);
    assert(sys_files(c)->slots[2].flags == NO_INHERIT);
    permissions();
    keyboard_ports();
    mmio();
    irq();
    failed_irq(true);
    failed_irq(false);
    slot.dma = &dma;
    dma_lifetime();
    last_operation();
    slot.dma = NULL;
    puts("Phase 9 DMA permissions, pinning, invalidation and recovery tests passed");
    int fd = claim();
    release_error = IO;
    assert(device(PACHA_DEVICE_QUIESCE, fd, &(uint64_t){1}) == IO);
    close_fd(fd);
    assert(slot.held && !slot.owner && claim() == IO);
    close_fd(2);
    assert(!c->runtime->live && !c->runtime->nodes.pages);
    c->runtime->devices = NULL;
    puts("Phase 8 device delegation, MMIO, IRQ races and teardown tests passed");
}
