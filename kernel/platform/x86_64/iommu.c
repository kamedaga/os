#include "iommu.h"
#include "local.h"

static unsigned cache_line;
extern void dma_report(uint64_t requester, uint64_t operation, const char *reason);
static int hold(struct pci_function *p, uint64_t operation, const char *reason)
{
    /* 応答が無い間は毎回のタイマーで同じ障害を出さず、最初の原因を保持する。 */
    if (!p->dma_failure) {
        p->dma_failure = reason;
        dma_report(p->slot.info.id, operation, reason);
    }
    return IO;
}

bool iommu_prepare(bool coherent)
{
    /* コヒーレントなページウォークなら、CPUの書込み順序の保証だけでよい。 */
    if (coherent)
        return true;
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(1));
    unsigned size = ((b >> 8) & 255) * 8;
    if (!(d & (1 << 19)) || !size || (size & (size - 1)))
        return false;
    /* 一基でも非コヒーレントなら全ユニットで同じCPUの書戻し粒度を使う。 */
    cache_line = size;
    return true;
}

void iommu_clean(const void *address, size_t bytes)
{
    /* VT-dのページウォークがCPUキャッシュを探査しない構成でも表を可視にする。
     * 完了語は独立ページに置き、装置の書込みをCPUの書戻しで壊さない。 */
    if (cache_line) {
        uintptr_t start = (uintptr_t)address;
        for (uintptr_t p = start & ~(uintptr_t)(cache_line - 1); p < start + bytes; p += cache_line)
            __asm__ volatile("clflush (%0)" : : "r"(p) : "memory");
    }
    __asm__ volatile("mfence" ::: "memory");
}

void iommu_post(struct iommu *unit, const struct descriptor *commands, unsigned count)
{
    /* 同時に発行する組は一つ。完了確認前にはキューも完了語も上書きしない。 */
    for (unsigned i = 0; i < count; ++i) {
        struct descriptor *entry = &unit->queue[unit->tail];
        *entry = commands[i];
        iommu_clean(entry, sizeof *entry);
        unit->tail = (unit->tail + 1) % (PAGE_SIZE / sizeof *entry);
    }
    *unit->doorbell = unit->tail * sizeof *unit->queue;
}

enum { ENTRIES = PAGE_SIZE / sizeof(uint64_t), LEAF_BYTES = ENTRIES * PAGE_SIZE };
_Static_assert(PACHA_TO_DEVICE == 1 && PACHA_FROM_DEVICE == 2 && PACHA_BIDIRECTIONAL == 3,
               "DMA directions must match IOMMU read and write permissions");
/* build() は最初のディレクトリだけに葉を接続する。先頭の予約分を除いた
 * 範囲だけを公開し、装置の用途別のpoolサイズはドライバに委ねる。 */
#define DIRECTORY_BYTES ((uint64_t)ENTRIES * LEAF_BYTES)
_Static_assert(DMA_BASE % LEAF_BYTES == 0 && DMA_BASE < DIRECTORY_BYTES,
               "DMA base must start at a leaf in the first directory");

static struct iommu *controller(const struct device_slot *s)
{
    return ((const struct pci_function *)s)->iommu;
}

static size_t context_bytes(const struct device_slot *s)
{
    /* VT-dのバス0は共有の固定表。直結ポートの二次バスは装置のpoolと寿命を揃える。 */
    return !controller(s)->amd && s->info.id >= 256 ? PAGE_SIZE : 0;
}

static size_t table_bytes(const struct device_slot *s, uint64_t limit)
{
    size_t pages = controller(s)->levels - 1 + (limit + LEAF_BYTES - 1) / LEAF_BYTES;
    return context_bytes(s) + pages * PAGE_SIZE;
}

static uint64_t pte(const struct iommu *unit, uint64_t pa, uint64_t access, uint64_t next)
{
    if (!next)
        pa |= unit->leaf_flags;
    return unit->amd ? pa | (access << 61) | (next << 9) | 1 : pa | access;
}

static void write_leaves(const struct iommu *unit, uint64_t *leaves,
                         const struct device *d, bool remove)
{
    uint64_t index = (d->range.address - DMA_BASE) / PAGE_SIZE;
    for (unsigned i = 0; i < d->mapping.count; ++i) {
        struct frame *f = d->mapping.pins[i].frame;
        uint64_t value = remove ? 0 : pte(unit, frame_phys(f->pool, f), d->mapping.direction, 0);
        __atomic_store_n(&leaves[index + i], value, __ATOMIC_RELEASE);
    }
}

static void update_leaves(const struct device_slot *s, const struct dma_domain *domain)
{
    const struct iommu *unit = controller(s);
    uint64_t *table = (uint64_t *)((uintptr_t)domain->tables + context_bytes(s));
    uint64_t *leaves = table + (unit->levels - 1) * ENTRIES;
    for (const struct device *d = domain->maps; d; d = d->mapping.next) {
        if (domain->removing ? d != domain->removing : d->mapping.published)
            continue;
        write_leaves(unit, leaves, d, domain->removing != NULL);
        uint64_t index = (d->range.address - DMA_BASE) / PAGE_SIZE;
        iommu_clean(&leaves[index], d->mapping.count * sizeof *leaves);
    }
}

static uint64_t build(const struct device_slot *s, const struct dma_domain *domain)
{
    /* IOVAは先頭1GiBに収まる。上位表は各一枚、2MiBごとに葉を一枚使う。
     * 旧表の無効化を確認した後だけ作り直し、隙間と撤去済みページを全て0に戻す。 */
    const struct iommu *unit = controller(s);
    uint64_t *table = (uint64_t *)((uintptr_t)domain->tables + context_bytes(s));
    size_t bytes = table_bytes(s, domain->limit);
    uint64_t root = (uintptr_t)table - unit->direct;
    page_zero(domain->tables, bytes);
    for (unsigned i = 0; i < unit->levels - 2; ++i)
        table[i * ENTRIES] = pte(unit, root + (i + 1) * PAGE_SIZE, 3, unit->levels - i - 1);
    uint64_t *directory = table + (unit->levels - 2) * ENTRIES;
    uint64_t *leaves = directory + ENTRIES;
    for (unsigned i = 0; i * LEAF_BYTES < domain->limit; ++i)
        directory[DMA_BASE / LEAF_BYTES + i] = pte(unit, (uintptr_t)&leaves[i * ENTRIES] - unit->direct, 3, 1);
    for (const struct device *d = domain->maps; d; d = d->mapping.next)
        write_leaves(unit, leaves, d, false);
    /* 二次バスのコンテキスト表も未使用部分まで0を主記憶へ反映してから公開する。 */
    iommu_clean(domain->tables, bytes);
    return root;
}

static bool queue_empty(const struct iommu *unit)
{
    uint64_t offset = unit->tail * sizeof *unit->queue;
    uint64_t head = *unit->head;
    /* QEMUのAMD-Viは折返し直前の末尾位置をHeadに残す。一周の境界でのみ
     * 先頭として扱う。完了語とTailの照合は省かず、他の範囲外の値も許さない。 */
    if (unit->amd && head == PAGE_SIZE)
        head = 0;
    return head == offset && *unit->doorbell == offset;
}

static int completion(struct iommu *unit)
{
    struct in_flight *flight = &unit->flight;
    /* 初回は起動コードから引き継いだキューを検査する。以後はこの
     * 編集区間だけが Tail を進め、完了語と Head・Tail の一致を
     * 確認したときだけ owner を外す。次の発行前に同じ MMIO を読み直さない。 */
    if (!flight->owner)
        return flight->operation || queue_empty(unit) ? OK : IO;
    uint32_t *word = (uint32_t *)(unit->direct + unit->completion);
    iommu_clean(word, sizeof *word);
    if (*(volatile uint32_t *)word != flight->token || !queue_empty(unit))
        return now() < flight->deadline ? AGAIN : IO;
    /* 別CPUが別装置の処理中に完了を観測しても、対応する発行元にだけ記録する。 */
    flight->owner->completed = flight->operation;
    flight->owner = NULL;
    return OK;
}

static int switch_table(struct device_slot *s, const struct dma_domain *domain,
                        uint64_t operation, uint64_t *done)
{
    struct pci_function *p = (struct pci_function *)s;
    struct iommu *unit = p->iommu;
    struct in_flight *flight = &unit->flight;
    bool live = domain && domain->state == DMA_ON;
    if (!live) {
        p->blocked = true;
        if (!pci_apply(p) || config_read(p, 0, 4) != s->info.start)
            return hold(p, operation, "PCI command or identity mismatch");
        if (!unit->ready(unit))
            return hold(p, operation, "IOMMU register mismatch");
        if (pci_pending(p)) {
            if (!p->stop_deadline)
                p->stop_deadline = now() + 100000000;
            return now() < p->stop_deadline ? AGAIN : hold(p, operation, "PCI transactions pending");
        }
        p->stop_deadline = 0;
    } else if (!unit->ready(unit) || config_read(p, 0, 4) != s->info.start) {
        return hold(p, operation, "Live DMA identity or IOMMU mismatch");
    }
    /* 撤去が完了するまで IOVA は再利用しない。非存在をキャッシュせず
     * 書込みバッファの排出も不要なら、追加は葉の書戻しだけで完了する。
     * 他の無効化が進行中なら通常経路で発行元と完了番号を照合する。 */
    if (live && !domain->removing && unit->add_without_invalidation && !flight->owner) {
        update_leaves(s, domain);
        *done = operation;
        return OK;
    }
    int error = completion(unit);
    if (!error && p->completed != operation) {
        /* 完了語はVT-dで32ビット。前の書込みとHeadの進行を確認した組だけを
         * 再利用する。上位の操作番号は64ビットで巻戻しを許さない。 */
        if (++flight->token == 0)
            ++flight->token;
        flight->operation = operation;
        flight->owner = p;
        flight->deadline = now() + 100000000;
        uint64_t *word = (uint64_t *)(unit->direct + unit->completion);
        *word = 0;
        iommu_clean(word, sizeof *word);
        if (live)
            update_leaves(s, domain);
        unit->publish(p, domain && !live ? build(s, domain) : 0, flight->token, live);
        error = completion(unit);
    }
    if (error)
        return error == AGAIN ? AGAIN : hold(p, operation, "IOMMU queue stalled");
    *done = p->completed;
    return OK;
}

static int master(struct device_slot *s, bool enable)
{
    struct pci_function *p = (struct pci_function *)s;
    const struct iommu *unit = p->iommu;
    p->dma_on = enable;
    p->blocked = false;
    if (unit->ready(unit) && pci_apply(p)) {
        p->dma_failure = NULL;
        return OK;
    }
    p->blocked = true;
    pci_apply(p);
    return hold(p, p->completed, "Bus master state unconfirmed");
}

static void retry(void)
{
    kick(&boot_runtime()->scheduler->cpus[0]);
}

static const struct dma_ops ops = {
    .window_bytes = DIRECTORY_BYTES - DMA_BASE,
    .bytes = table_bytes,
    .switch_table = switch_table,
    .master = master,
    .retry = retry,
};

void iommu_install(struct iommu *unit, unsigned index, unsigned domains)
{
    unit->flight.token = 1; /* 起動中の全無効化で1を使用済み。 */
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        if (p->unit_index == index && p->domain_id && p->domain_id < domains) {
            p->iommu = unit;
            p->slot.dma = &ops;
        }
    }
}

bool dma_available(void)
{
    for (unsigned i = 0; i < pci_bus.count; ++i)
        if (functions[i].slot.dma)
            return true;
    return false;
}
