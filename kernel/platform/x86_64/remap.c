#include "iommu.h"

/* 割込み表は起動時に固定する。通常DMAは発行元ごとのコンテキストで制御し、
 * enableの前後は変換を拒否する。MSIの許可からDMAの許可を導かない。 */
enum {
    CAP = 0x08, ECAP = 0x10, COMMAND = 0x18, STATUS = 0x1c, ROOT = 0x20,
    HEAD = 0x80, TAIL = 0x88, QUEUE = 0x90, IRTA = 0xb8,
    TRANSLATE = 1u << 31, SET_ROOT = 1u << 30, QUEUED = 1u << 26,
    REMAP = 1u << 25, SET_IRTA = 1u << 24, COMPAT = 1u << 23,
    CAP_DOMAINS = 7, EXT_COHERENT = 1, EXT_SNOOP = 1 << 7, LEAF_SNOOP = 1 << 11,
    CAP_RWBF = 1 << 4, CAP_CACHING_MODE = 1 << 7,
    CAP_WIDTHS = 0x1f00, CAP_39_BIT = 1 << 9, CAP_48_BIT = 1 << 10,
    EXT_QUEUED = 1 << 1, EXT_REMAP = 1 << 3,
    ALL_CONTEXTS = 0x11, ALL_TRANSLATIONS = 0x12, DOMAIN_TRANSLATIONS = 0x22, ALL_INTERRUPTS = 4,
    DRAIN_READ_WRITE = 3 << 6, FENCED_STATUS_WRITE = 5 | (1 << 5) | (1 << 6),
    IRTA_256_ENTRIES = 7,
};
/* DRHDごとにレジスタと表の寿命を揃える。共通のキュー操作は先頭のunitだけを見る。 */
struct vtd {
    struct iommu unit;
    volatile uint32_t *regs;
    struct descriptor *bus_root, *contexts;
    uint64_t root_pa, context_pa;
};
static struct vtd controllers[MAX_REMAPPERS];
static struct vtd *ioapic_unit[DEVICE_SLOTS];
static bool active;

static struct descriptor completion_write(const struct vtd *t, uint32_t token)
{
    return (struct descriptor){((uint64_t)token << 32) | FENCED_STATUS_WRITE, t->unit.completion};
}

static uint64_t read64(const struct vtd *t, unsigned at)
{
    return *(volatile uint64_t *)(t->regs + at / 4);
}

static void write64(const struct vtd *t, unsigned at, uint64_t value)
{
    *(volatile uint64_t *)(t->regs + at / 4) = value;
}

static bool command(const struct vtd *t, uint32_t value)
{
    t->regs[COMMAND / 4] = value;
    uint64_t until = now() + 100000000;
    while ((t->regs[STATUS / 4] & value) != value) {
        if (now() >= until)
            return false;
        pause_cpu();
    }
    return true;
}

static bool ready(const struct iommu *unit)
{
    const struct vtd *t = (const struct vtd *)unit;
    unsigned required = TRANSLATE | REMAP | QUEUED;
    /* 有効ビットだけではどの表を使っているか分からない。別の表での完了を
     * こちらのページの再利用許可として扱わない。 */
    return t->regs && (t->regs[STATUS / 4] & (required | COMPAT)) == required &&
           read64(t, ROOT) == t->root_pa && read64(t, QUEUE) == t->root_pa + 2 * PAGE_SIZE &&
           read64(t, IRTA) == ((t->root_pa + PAGE_SIZE) | IRTA_256_ENTRIES);
}

bool remap_ready(void)
{
    return active;
}

bool remap_intx_ready(unsigned index)
{
    /* IOAPICの要求元IDはPCI装置と異なる。担当が不明・停止中ならピンを開けない。 */
    if (index >= DEVICE_SLOTS)
        return false;
    struct vtd *t = ioapic_unit[index];
    return !active || (t && ready(&t->unit));
}

bool remap_destination(unsigned index, uint32_t *dest)
{
    if (!remap_intx_ready(index))
        return false;
    *dest = active ? ((DEVICE_SLOTS + index) << 17) | (1 << 16) : (uint32_t)lapic_ids[0] << 24;
    return true;
}

static struct descriptor interrupt(uint64_t source, unsigned vector, bool level)
{
    /* xAPICの宛先は上位語のビット8〜15。SVT=1、SQ=0でBDF全体を照合する。 */
    return (struct descriptor){
        (uint64_t)lapic_ids[0] << 40 | vector << 16 | (uint64_t)level << 4 | 1, (1 << 18) | source,
    };
}

static void publish(struct pci_function *p, uint64_t root, uint32_t token, bool live)
{
    struct vtd *t = (struct vtd *)p->iommu;
    /* 稼働中は同じコンテキストの葉だけが変わる。専用の DID で
     * 変換を排出し、撤去したページを返す前に必ず完了を待つ。 */
    if (live) {
        const struct descriptor update[] = {
            {DOMAIN_TRANSLATIONS | DRAIN_READ_WRITE | ((uint64_t)p->domain_id << 16), 0},
            completion_write(t, token),
        };
        iommu_post(&t->unit, update, 2);
        return;
    }
    unsigned bus = (unsigned)p->slot.info.id >> 8;
    struct descriptor *table = bus ? p->slot.pool->domain.tables : t->contexts;
    struct descriptor *context = &table[p->slot.info.id & 255];
    if (root) {
        /* 装置ごとのDIDと変換幅が見えてからPresentを立てる。 */
        context->hi = (p->domain_id << 8) | (t->unit.levels - 2);
        iommu_clean(context, sizeof *context);
        context->lo = root | 1;
        iommu_clean(context, sizeof *context);
        t->bus_root[bus].lo = (bus ? root - PAGE_SIZE : t->context_pa) | 1;
    } else {
        context->lo = 0;
        iommu_clean(context, sizeof *context);
        context->hi = 0;
        iommu_clean(context, sizeof *context);
        /* 二次バスは直結の単一機能だけを登録する。バス0は別装置の表も生きる。 */
        bool empty = true;
        if (!bus)
            for (unsigned i = 0; i < 256; ++i)
                empty &= !t->contexts[i].lo;
        if (empty)
            t->bus_root[bus].lo = 0;
    }
    iommu_clean(&t->bus_root[bus], sizeof *t->bus_root);
    /* 旧DIDと不在エントリの両方を消す。読取り・書込み排出を指定したIOTLB
     * 無効化の後、フェンス付き完了書込みまでを同一のキューで順序付ける。 */
    const struct descriptor commands[] = {
        {ALL_CONTEXTS, 0}, {ALL_TRANSLATIONS | DRAIN_READ_WRITE, 0}, completion_write(t, token),
    };
    iommu_post(&t->unit, commands, 3);
}

static void route_interrupts(struct vtd *t, unsigned index, uint64_t address)
{
    struct descriptor *table = t->bus_root + PAGE_SIZE / sizeof *table;
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        uint64_t id = p->slot.info.id;
        if (p->slot.modes & PACHA_INTX) {
            uint32_t source = ioapic_source(address, p->gsi);
            if (source <= UINT16_MAX) {
                table[DEVICE_SLOTS + i] = interrupt(source, PCI_VECTOR + i, true);
                ioapic_unit[i] = t;
            }
        }
        if (!p->domain_id || p->unit_index != index)
            continue;
        table[i] = interrupt(id, PCI_VECTOR + i, false);
        pci_messages(p, 0xfee00018 | (i << 5), &t->unit);
    }
}

static bool start_unit(struct vtd *t, unsigned drain)
{
    /* ファームウェアの変換を残さない。先頭から全コンテキスト、IOTLB、割込み表、
     * 完了書込みの順。完了を確認するまでバスマスタ有効化の条件は成立しない。 */
    struct descriptor *q = t->unit.queue;
    volatile uint32_t *done = (volatile uint32_t *)(t->unit.direct + t->unit.completion);
    q[0].lo = ALL_CONTEXTS;
    q[1].lo = ALL_TRANSLATIONS | drain;
    q[2].lo = ALL_INTERRUPTS;
    q[3] = completion_write(t, 1);
    /* 新規のPresentも含め常に無効化する。RWBF機でもこの無効化に書込み排出が伴う。 */
    iommu_clean(t->bus_root, 5 * PAGE_SIZE);
    write64(t, ROOT, t->root_pa);
    if (!command(t, SET_ROOT))
        return false;
    write64(t, TAIL, 0);
    write64(t, QUEUE, t->root_pa + 2 * PAGE_SIZE);
    if (!command(t, QUEUED))
        return false;
    write64(t, IRTA, (t->root_pa + PAGE_SIZE) | IRTA_256_ENTRIES);
    if (!command(t, QUEUED | SET_IRTA))
        return false;
    write64(t, TAIL, 4 * sizeof *q);
    uint64_t until = now() + 100000000;
    while (*done != 1 || read64(t, HEAD) != 4 * sizeof *q) {
        if (now() >= until)
            return false;
        pause_cpu();
    }
    return command(t, QUEUED | REMAP) && command(t, QUEUED | REMAP | TRANSLATE) && ready(&t->unit);
}

/* 一部の Intel 4 系列は書込みバッファの排出が必要でも RWBF を
 * 報告しない。該当するホストブリッジでは従来通り無効化を発行する。 */
static bool needs_write_flush(void)
{
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        switch (functions[i].slot.info.start) {
        case 0x2a408086:
        case 0x2e008086:
        case 0x2e108086:
        case 0x2e208086:
        case 0x2e308086:
        case 0x2e408086:
        case 0x2e908086:
            return true;
        }
    }
    return false;
}

bool remap_init(uintptr_t direct, const struct remap_plan *plan, uint64_t pages, unsigned index)
{
    struct vtd *t = &controllers[index];
    t->regs = (volatile uint32_t *)(direct + plan->address);
    uint64_t cap = read64(t, CAP), ext = read64(t, ECAP);
    const unsigned required = EXT_QUEUED | EXT_REMAP;
    if (!pages || !(cap & CAP_WIDTHS) || (ext & required) != required ||
        (t->regs[STATUS / 4] & (TRANSLATE | REMAP | QUEUED)) || !iommu_prepare(ext & EXT_COHERENT))
        return true;

    t->root_pa = pages;
    t->bus_root = (struct descriptor *)(direct + pages);
    t->context_pa = pages + 3 * PAGE_SIZE;
    t->contexts = (struct descriptor *)(direct + t->context_pa);
    t->unit = (struct iommu){
        .direct = direct, .levels = cap & CAP_48_BIT ? 4 : cap & CAP_39_BIT ? 3 : 0,
        .add_without_invalidation = !(cap & (CAP_CACHING_MODE | CAP_RWBF)) && !needs_write_flush(),
        .queue = (struct descriptor *)(direct + pages + 2 * PAGE_SIZE), .tail = 4,
        .leaf_flags = ext & EXT_SNOOP ? LEAF_SNOOP : 0,
        .completion = pages + 4 * PAGE_SIZE, .head = (volatile uint64_t *)(t->regs + HEAD / 4),
        .doorbell = (volatile uint64_t *)(t->regs + TAIL / 4), .ready = ready, .publish = publish,
    };
    route_interrupts(t, index, plan->address);
    /* CAPの排出能力を記述子のDR/DWへ移す。片方でも欠ければDMAは委譲できない。 */
    unsigned drain = (cap >> 48) & DRAIN_READ_WRITE;
    if (!start_unit(t, drain))
        return false;
    active = true;
    unsigned nd = cap & CAP_DOMAINS;
    if (t->unit.levels && drain == DRAIN_READ_WRITE && nd <= 6)
        iommu_install(&t->unit, index, 1u << (4 + 2 * nd));
    return true;
}
