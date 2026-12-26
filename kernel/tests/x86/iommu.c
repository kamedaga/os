#include "iommu.h"
#include "local.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* QEMUのキューはTailへの書込み中に処理が終わる。ここでは同じ切替処理に対して
 * Head、完了語、停止応答を別々に進め、遅延だけで資源を返さないことを調べる。 */
struct pci_function functions[DEVICE_SLOTS];
struct device_bus pci_bus = {.count = 2};
static _Alignas(PAGE_SIZE) struct descriptor queue[256];
enum {
    entries = PAGE_SIZE / sizeof(uint64_t),
    leaf_count = entries - DMA_BASE / (entries * PAGE_SIZE),
};
static _Alignas(PAGE_SIZE) uint64_t word, tables[2 + leaf_count][entries];
static volatile uint64_t head = 4080, tail = 4080;
static uint64_t time_ns, root;
static unsigned token, reports;
static bool running = true, pending, writable = true;

uint64_t now(void) { return time_ns; }
struct sys_runtime *boot_runtime(void) { __builtin_trap(); }
void kick(struct cpu *cpu) { (void)cpu; __builtin_trap(); }
void page_zero(void *p, size_t n) { memset(p, 0, n); }
uint64_t frame_phys(const struct buddy *b, const struct frame *f)
{
    return b->physical + (f - b->frames) * PAGE_SIZE;
}

void dma_report(uint64_t requester, uint64_t operation, const char *reason)
{
    assert(requester < 2 && operation && reason[0]);
    ++reports;
}

bool pci_apply(struct pci_function *p)
{
    return p->blocked || writable;
}

uint32_t config_read(struct pci_function *p, unsigned at, unsigned width)
{
    if (!at && width == 4)
        return p->slot.info.start;
    assert(at == p->pcie + 10u && width == 2);
    return pending ? 32 : 0;
}

static bool ready(const struct iommu *unit) { return unit && running; }

static void publish(struct pci_function *p, uint64_t address, uint32_t value, bool live)
{
    assert(p->blocked != live && !pending);
    assert(!*(uint32_t *)(p->iommu->direct + p->iommu->completion));
    token = value;
    root = address;
    iommu_post(p->iommu, &(struct descriptor){value, address}, 1);
}

static int change(unsigned index, const struct dma_domain *domain, uint64_t id)
{
    struct device_slot *s = &functions[index].slot;
    uint64_t done = 0;
    int error = s->dma->switch_table(s, domain, id, &done);
    assert(done == (error ? 0 : id));
    return error;
}

static void check_pages(const struct dma_ops *ops)
{
    /* 2MiB境界の両側に連続しないページを置き、上限までの未使用領域も検査する。 */
    struct frame frames[3] = {0};
    struct buddy ram = {.physical = 0x4000000, .frames = frames};
    frames[0].pool = frames[2].pool = &ram;
    struct page_pin pins[2] = {{.frame = frames}, {.frame = frames + 2}};
    struct device d = {
        .range = {2 * DMA_BASE - PAGE_SIZE, 2 * PAGE_SIZE},
        .mapping = {.count = 2, .pins = pins, .direction = PACHA_FROM_DEVICE},
    };
    struct dma_domain domain = {.limit = ops->window_bytes, .maps = &d, .tables = tables};
    assert(DMA_BASE + ops->window_bytes == (UINT64_C(1) << 30));
    assert(ops->bytes(&functions[0].slot, ops->window_bytes) == sizeof tables);
    assert(ops->bytes(&functions[0].slot, PAGE_SIZE) == 3 * PAGE_SIZE);
    memset(tables, 0xff, sizeof tables);
    assert(change(0, &domain, 1) == AGAIN && tail == 0 && queue[255].lo == 2);
    assert(root == (uintptr_t)tables);
    uint64_t directory_flags = (UINT64_C(3) << 61) | (1 << 9) | 1;
    assert(tables[1][entries - 1] == ((uintptr_t)tables[1 + leaf_count] | directory_flags));
    uint64_t flags = (UINT64_C(2) << 61) | 1;
    for (unsigned i = 0; i < ops->window_bytes / PAGE_SIZE; ++i) {
        uint64_t expected = i == 511 ? flags | ram.physical :
                            i == 512 ? flags | (ram.physical + 2 * PAGE_SIZE) : 0;
        assert(tables[2 + i / 512][i % 512] == expected);
    }
    word = token;
    assert(change(0, &domain, 1) == AGAIN);
    head = 4096;
    word = token - 1;
    assert(change(0, &domain, 1) == AGAIN);
    word = token;
    assert(change(0, &domain, 1) == OK);
    assert(ops->master(&functions[0].slot, true) == OK && functions[0].dma_on);
    /* pool末尾の追加・撤去中も既存の境界を跨ぐ写像は維持する。 */
    const unsigned last = ops->window_bytes / PAGE_SIZE - 1;
    d.mapping.published = true;
    struct device extra = {
        .range = {DMA_BASE + ops->window_bytes - PAGE_SIZE, PAGE_SIZE},
        .mapping = {.count = 1, .pins = pins, .direction = PACHA_FROM_DEVICE},
    };
    d.mapping.next = &extra;
    domain.state = DMA_ON;
    for (unsigned i = 0; i < 2; ++i) {
        domain.removing = i ? &extra : NULL;
        assert(change(0, &domain, 10 + i) == AGAIN);
        assert(functions[0].dma_on && !functions[0].blocked);
        assert(tables[2 + last / entries][last % entries] == (i ? 0 : (flags | ram.physical)));
        assert(tables[2][511] == (flags | ram.physical));
        assert(tables[3][0] == (flags | (ram.physical + 2 * PAGE_SIZE)));
        head = tail;
        word = token;
        assert(change(0, &domain, 10 + i) == OK);
    }
    assert(change(0, NULL, 2) == AGAIN && !root && functions[0].blocked);
    /* 別装置が先に完了を観測しても、元の装置に対応する番号だけを残す。 */
    head = tail;
    word = token;
    assert(change(1, NULL, 3) == AGAIN && functions[0].completed == 2);
    assert(functions[1].completed == 0 && !word);
}

static void secondary_context(struct iommu unit)
{
    /* NECのVT-dと同じ4段・SCあり・非コヒーレントな構成を模擬する。
     * 初回公開時は二次バス用の1ページも全体を初期化してからルートを渡す。 */
    struct frame frame = {0};
    struct buddy ram = {.physical = UINT64_C(0x100001000), .frames = &frame};
    frame.pool = &ram;
    struct page_pin pin = {.frame = &frame};
    struct device d = {
        .range = {DMA_BASE, PAGE_SIZE},
        .mapping = {.count = 1, .pins = &pin, .direction = PACHA_TO_DEVICE},
    };
    struct dma_domain domain = {.limit = PAGE_SIZE, .maps = &d, .tables = tables};
    struct device_slot *s = &functions[1].slot;
    s->info.id = 0x100;
    unit.amd = false;
    unit.levels = 4;
    unit.leaf_flags = 1 << 11;
    unit.tail = tail / sizeof *queue;
    assert(iommu_prepare(false));
    iommu_install(&unit, 0, 64);
    assert(s->dma->bytes(s, PAGE_SIZE) == 5 * PAGE_SIZE);
    memset(tables, 0xff, sizeof tables);
    assert(change(1, &domain, 5) == AGAIN && root == (uintptr_t)tables[1]);
    for (unsigned i = 0; i < 512; ++i)
        assert(!tables[0][i]);
    assert(tables[1][0] == ((uintptr_t)tables[2] | 3));
    assert(tables[2][0] == ((uintptr_t)tables[3] | 3));
    assert(tables[3][1] == ((uintptr_t)tables[4] | 3));
    assert(tables[4][0] == (ram.physical | unit.leaf_flags | 1) && !tables[4][1]);
    word = token;
    head = tail;
    assert(change(1, &domain, 5) == OK);
    assert(s->dma->master(s, true) == OK);
    domain.state = DMA_ON;
    d.mapping.published = true;
    struct device extra = {
        .range = {DMA_BASE + PAGE_SIZE, PAGE_SIZE},
        .mapping = {.count = 1, .pins = &pin, .direction = PACHA_TO_DEVICE},
    };
    d.mapping.next = &extra;
    unit.add_without_invalidation = true;
    uint64_t previous = tail;
    assert(change(1, &domain, 6) == OK && tail == previous);
    assert(tables[4][1] == tables[4][0]);
    extra.mapping.published = true;
    domain.removing = &extra;
    assert(change(1, &domain, 7) == AGAIN && tail != previous && !tables[4][1]);
    word = token;
    assert(change(1, &domain, 7) == AGAIN);
    head = tail;
    assert(change(1, &domain, 7) == OK);
    assert(change(1, NULL, 8) == AGAIN);
    word = token;
    head = tail;
    assert(change(1, NULL, 8) == OK && s->dma->master(s, false) == OK);
}

static void independent_queues(void)
{
    static _Alignas(PAGE_SIZE) struct descriptor rings[2][256];
    uint64_t words[2] = {0}, heads[2] = {0}, tails[2] = {0};
    struct iommu units[2];
    for (unsigned i = 0; i < 2; ++i)
        functions[i] = (struct pci_function){.unit_index = i, .domain_id = 1};
    for (unsigned i = 0; i < 2; ++i) {
        units[i] = (struct iommu){
            .levels = 3, .queue = rings[i], .completion = (uintptr_t)&words[i],
            .head = &heads[i], .doorbell = &tails[i], .ready = ready, .publish = publish,
        };
        iommu_install(&units[i], i, 16);
        assert(change(i, NULL, 1) == AGAIN && rings[i][0].lo == 2);
    }
    /* 同じ操作番号でも、別ユニットの完了から一方の表を回収できない。 */
    heads[0] = tails[0];
    heads[1] = tails[1];
    words[1] = 2;
    assert(change(1, NULL, 1) == OK);
    assert(change(0, NULL, 1) == AGAIN && !functions[0].completed);
    words[0] = 2;
    assert(change(0, NULL, 1) == OK);
}

int main(void)
{
    struct iommu unit = {
        .amd = true, .levels = 3, .queue = queue, .tail = 255, .completion = (uintptr_t)&word,
        .head = &head, .doorbell = &tail, .ready = ready, .publish = publish,
    };
    functions[1].slot.info.id = 1;
    functions[0].domain_id = 2;
    functions[1].domain_id = 1;
    assert(iommu_prepare(true));
    iommu_install(&unit, 0, 2);
    assert(!functions[0].slot.dma && functions[1].slot.dma);
    iommu_install(&unit, 0, 3);
    const struct dma_ops *ops = functions[0].slot.dma;
    assert(dma_available() && ops && functions[1].slot.dma == ops);
    check_pages(ops);
    struct pci_function *p = &functions[1];
    word = token;
    head = tail + PAGE_SIZE;
    assert(change(1, NULL, 3) == AGAIN);
    time_ns += 100000000;
    assert(change(1, NULL, 3) == IO && change(1, NULL, 3) == IO && reports == 1);
    head = tail;
    assert(change(1, NULL, 3) == OK && ops->master(&p->slot, false) == OK && !p->dma_failure);
    p->pcie = 0x40;
    pending = true;
    assert(change(1, NULL, 4) == AGAIN && p->blocked);
    time_ns += 100000000;
    assert(change(1, NULL, 4) == IO && reports == 2 && p->completed == 3);
    pending = false;
    running = false;
    assert(change(1, NULL, 4) == IO && p->completed == 3);
    running = true;
    assert(change(1, NULL, 4) == AGAIN);
    word = token;
    head = tail;
    assert(change(1, NULL, 4) == OK);
    writable = false;
    assert(ops->master(&p->slot, false) == IO && p->blocked);
    writable = true;
    assert(ops->master(&p->slot, false) == OK && !p->blocked && !p->dma_failure);
    secondary_context(unit);
    independent_queues();
    puts("Phase 9 IOMMU queue, page boundaries and timeout recovery tests passed");
}
