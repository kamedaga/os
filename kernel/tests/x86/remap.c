#include "iommu.h"
#include <assert.h>
#include <stdio.h>

/* 装置のDMAとそのINTxを別のDRHDに通す。単一ユニットのQEMUでは
 * PCIの担当をIOAPICにも使ってしまう誤りを検出できない。 */
const uint8_t lapic_ids[MAX_CPUS] = {7};
struct pci_function functions[DEVICE_SLOTS];
struct device_bus pci_bus = {.count = 3};
enum { CAP = 0x08, ECAP = 0x10, COMMAND = 0x18, STATUS = 0x1c,
       ROOT = 0x20, HEAD = 0x80, TAIL = 0x88, QUEUE = 0x90, IRTA = 0xb8 };
static _Alignas(PAGE_SIZE) union {
    uint32_t word[1024];
    uint64_t pair[512];
} regs[2];
static _Alignas(PAGE_SIZE) struct {
    struct descriptor root[256], interrupts[256], queue[256], contexts[256];
    uint32_t done[1024];
} tables[2];
static struct iommu *installed[2];

uint64_t now(void)
{
    /* MMIOの応答は待機側の時計読取りで進める。誤ったキューや完了番地に
     * 書いても同じユニットの完了として扱わない。 */
    static uint64_t elapsed;
    for (unsigned i = 0; i < 2; ++i) {
        volatile uint32_t *w = regs[i].word;
        volatile uint64_t *r = regs[i].pair;
        w[STATUS / 4] = w[COMMAND / 4];
        if (r[TAIL / 8] == r[HEAD / 8])
            continue;
        assert(r[QUEUE / 8] == (uintptr_t)tables[i].queue);
        assert(r[TAIL / 8] == 4 * sizeof(struct descriptor));
        const struct descriptor *q = tables[i].queue;
        assert(q[0].lo == 0x11 && q[1].lo == 0xd2 && q[2].lo == 4);
        assert(q[3].hi == (uintptr_t)tables[i].done && (uint32_t)q[3].lo == 0x65);
        tables[i].done[0] = q[3].lo >> 32;
        r[HEAD / 8] = r[TAIL / 8];
    }
    return elapsed += 1000;
}

uint32_t ioapic_source(uint64_t address, uint8_t gsi)
{
    if (address == (uintptr_t)&regs[0] && gsi == 21)
        return 0xf7;
    if (address == (uintptr_t)&regs[1] && gsi == 20)
        return 0xf8;
    return UINT32_MAX;
}

void pci_messages(struct pci_function *p, uint32_t address, struct iommu *unit)
{
    assert(!p->iommu && address == (0xfee00018 | p->index << 5));
    p->iommu = unit;
}

bool iommu_prepare(bool coherent) { return coherent; }
void iommu_clean(const void *address, size_t bytes) { assert(address && bytes == sizeof tables[0]); }
void iommu_post(struct iommu *unit, const struct descriptor *q, unsigned count)
{
    /* 葉だけを更新する場合も、対象 DID の読み書きの排出と
     * フェンス付き完了が同じキューにこの順で並ぶ。 */
    assert(unit == installed[1] && count == 2);
    assert(q[0].lo == 0x700e2 && !q[0].hi);
    assert(q[1].lo == (UINT64_C(37) << 32 | 0x65) && q[1].hi == unit->completion);
}

void iommu_install(struct iommu *unit, unsigned i, unsigned domains)
{
    assert(i < 2 && !installed[i] && domains == 16 && unit->ready(unit));
    installed[i] = unit;
}

int main(void)
{
    uint32_t dest;
    assert(!remap_ready() && remap_destination(0, &dest) && dest == 7u << 24);
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        p->slot.info.id = 0x28 + i;
        p->index = p->unit_index = i;
        p->domain_id = 1;
        p->slot.modes = PACHA_INTX;
        p->gsi = 20 + i;
    }
    for (unsigned i = 0; i < 2; ++i) {
        regs[i].pair[CAP / 8] = (UINT64_C(3) << 54) | (1 << 9);
        if (i)
            regs[i].pair[CAP / 8] |= 1 << 7;
        regs[i].pair[ECAP / 8] = 11;
        struct remap_plan plan = {.address = (uintptr_t)&regs[i]};
        assert(remap_init(0, &plan, (uintptr_t)&tables[i], i));
        assert(remap_ready() && installed[i] && installed[i] == functions[i].iommu);
        assert(installed[i]->add_without_invalidation == !i);
        assert(regs[i].pair[ROOT / 8] == (uintptr_t)&tables[i]);
        const struct descriptor *ir = tables[i].interrupts;
        assert(ir[i].hi == ((1 << 18) | (0x28 + i)) && !ir[1 - i].lo);
        assert(ir[DEVICE_SLOTS + 1 - i].hi == ((1 << 18) | (0xf7 + i)));
        assert(!ir[DEVICE_SLOTS + i].lo && !ir[DEVICE_SLOTS + 2].lo);
        assert(remap_destination(1 - i, &dest));
        assert(dest == (((DEVICE_SLOTS + 1 - i) << 17) | 0x10000));
        if (!i)
            assert(!remap_intx_ready(0));
    }
    functions[1].domain_id = 7;
    installed[1]->publish(&functions[1], 0, 37, true);
    /* 担当不明、表の変更、互換形式の再有効化では従来形式に戻さない。 */
    dest = 123;
    assert(!remap_destination(2, &dest) && dest == 123);
    regs[0].pair[IRTA / 8] ^= PAGE_SIZE;
    assert(!remap_destination(1, &dest) && dest == 123 && remap_intx_ready(0));
    regs[0].pair[IRTA / 8] ^= PAGE_SIZE;
    regs[1].word[STATUS / 4] |= 1 << 23;
    assert(!remap_intx_ready(0) && remap_intx_ready(1));
    /* RWBF が立つ場合と、報告漏れのあるブリッジの両方で
     * 新規追加時の無効化が必要になる。 */
    for (unsigned i = 0; i < 2; ++i) {
        installed[0] = functions[0].iommu = NULL;
        functions[2].slot.info.start = i ? 0x2a408086 : 0;
        __builtin_memset(&regs[0], 0, sizeof regs[0]);
        __builtin_memset(&tables[0], 0, sizeof tables[0]);
        regs[0].pair[CAP / 8] = (UINT64_C(3) << 54) | (1 << 9) | (i ? 0 : 1 << 4);
        regs[0].pair[ECAP / 8] = 11;
        struct remap_plan plan = {.address = (uintptr_t)&regs[0]};
        assert(remap_init(0, &plan, (uintptr_t)&tables[0], 0));
        assert(installed[0] && !installed[0]->add_without_invalidation);
    }
    puts("VT-d independent DMA and IOAPIC routing tests passed");
}
