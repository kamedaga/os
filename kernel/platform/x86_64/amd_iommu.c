#include "iommu.h"

enum {
    DEVICE_TABLE = 0x00, COMMAND_BASE = 0x08, CONTROL = 0x18, EXCLUSION = 0x20, FEATURES = 0x30,
    HEAD = 0x2000, TAIL = 0x2008, STATUS = 0x2020,
    ENABLE = 1, COHERENT = 1 << 10, COMMAND_ENABLE = 1 << 12, COMMAND_RUN = 1 << 4,
    INVALIDATE_ALL = 1 << 6, TABLE_PAGES = 512, DTE_VALID = 1, TRANSLATE = 2,
    IOAPIC = 1, STORE_FLUSH = 5, GUEST_APIC = 1 << 17,
    IR_BITS = 11, IR_ENTRIES = 1 << IR_BITS, IR_PAGES = IR_ENTRIES * sizeof(uint32_t) / PAGE_SIZE,
};
#define DTE_WRITE (UINT64_C(1) << 62)
#define FORCE_COHERENT (UINT64_C(1) << 60)
#define QUEUE_SIZE_256 (UINT64_C(8) << 56)
#define ALL_PAGES (UINT64_C(0x7ffffffffffff000) | 3) /* S=1、PDE=1 */
struct device_entry { uint64_t translation, domain, interrupts, reserved; };
/* IVRSは同じ物理ユニットを指す複数のIVHDを1件にまとめて渡す。 */
static struct iommu amd;
static volatile uint64_t *regs;
static struct device_entry *entries;
static uint64_t table_pa, queue_pa, completion_pa;

size_t amd_boot_pages(void)
{
    return TABLE_PAGES + 2 + DEVICE_SLOTS * IR_PAGES;
}

static bool ready(const struct iommu *unit)
{
    const uint64_t required = ENABLE | COMMAND_ENABLE | COHERENT;
    return unit == &amd && (regs[CONTROL / 8] & (required | GUEST_APIC)) == required && (regs[STATUS / 8] & COMMAND_RUN) &&
           !(regs[EXCLUSION / 8] & ENABLE) && regs[DEVICE_TABLE / 8] == (table_pa | (TABLE_PAGES - 1)) &&
           regs[COMMAND_BASE / 8] == (queue_pa | QUEUE_SIZE_256);
}

static struct descriptor completion_write(uint32_t token)
{
    return (struct descriptor){(UINT64_C(1) << 60) | completion_pa | STORE_FLUSH, token};
}

static void publish(struct pci_function *p, uint64_t root, uint32_t token, bool live)
{
    struct device_entry *entry = &entries[p->slot.info.id];
    /* 葉の更新中も既存のキューと割込みの経路は有効なまま保つ。 */
    if (!live) {
        /* V=0では未変換のまま通る。遮断時はV=1、TV=0を保つ。割込み権限は
         * 別の語にあり、DMAを有効にしても装置からの任意のMSIを許さない。 */
        uint64_t mode = (UINT64_C(3) << 61) | (3 << 9) | TRANSLATE;
        entry->translation = DTE_VALID | (root ? root | mode : 0);
        iommu_clean(entry, sizeof *entry);
    }
    /* この装置のDTE、同じドメインの中間表と葉の順に無効化する。
     * 他のドメインの変換を捨てず、Flush付き完了書込みまでを一組で発行する。 */
    const struct descriptor commands[] = {
        {(UINT64_C(2) << 60) | p->slot.info.id, 0},
        {(UINT64_C(3) << 60) | (entry->domain << 32), ALL_PAGES},
        completion_write(token),
    };
    iommu_post(p->iommu, commands, 3);
}

static void prepare_entries(uintptr_t direct, const struct remap_plan *plan)
{
    /* 未列挙の要求元も含めて既定値を遮断にする。IOAPICだけは既存の経路を使う。
     * 特殊要求元と別名は通常の装置に委譲されないようにACPI側で除外済み。 */
    for (unsigned i = 0; i <= UINT16_MAX; ++i) {
        entries[i].translation = DTE_VALID;
        entries[i].interrupts = 1;
    }
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct special_source *s = &plan->specials[i];
        struct device_entry *entry = &entries[s->id];
        uint64_t management = (s->settings >> 4) & 3;
        entry->domain = management << 40;
        /* AMD Erratum 63。SysMgt=1の管理用メッセージにはIWが必要になる。 */
        if (management == 1)
            entry->translation |= DTE_WRITE;
        if (s->kind == IOAPIC)
            entry->interrupts = 0;
    }
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        if (!p->domain_id)
            continue;
        struct device_entry *entry = &entries[p->slot.info.id];
        entry->domain = p->domain_id;
        if (!p->msi && !p->msix)
            continue;
        /* AMD IOMMU 48882のDTEと32ビットIRTE。MSIデータ下位11ビットを
         * 全て受けても隣の装置の表に届かない。0以外は無効のままにする。
         * ベクタと表は起動時に固定し、DMAの許可・撤去では変更しない。 */
        uint64_t address = completion_pa + PAGE_SIZE + i * IR_PAGES * PAGE_SIZE;
        uint32_t *table = (uint32_t *)(direct + address);
        table[0] = ((PCI_VECTOR + i) << 16) | ((uint32_t)lapic_ids[0] << 8) | 1;
        entry->interrupts = (UINT64_C(2) << 60) | address | (IR_BITS << 1) | 1;
        pci_messages(p, 0xfee00000, &amd);
    }
}

static bool start_unit(uintptr_t direct, uint8_t flags)
{
    struct descriptor *commands = (struct descriptor *)(direct + queue_pa);
    /* ファームウェアの旧ドメイン番号は不明なので起動時だけ全無効化する。 */
    commands[0] = (struct descriptor){UINT64_C(8) << 60, 0};
    commands[1] = completion_write(1);
    iommu_clean(entries, amd_boot_pages() * PAGE_SIZE);
    regs[DEVICE_TABLE / 8] = table_pa | (TABLE_PAGES - 1);
    regs[COMMAND_BASE / 8] = queue_pa | QUEUE_SIZE_256;
    /* ファームウェアのキュー位置を引き継ぐと先頭の全無効化を飛ばし得る。 */
    regs[HEAD / 8] = 0;
    regs[TAIL / 8] = 0;
    /* IVHDのHTトンネル、PassPW、ResPassPW、Isocの推奨設定だけを反映する。 */
    unsigned policy = (flags & 1u) << 1 | (flags & 6u) << 7 | (flags & 8u) << 8;
    regs[CONTROL / 8] = COMMAND_ENABLE | COHERENT | ENABLE | policy;
    uint64_t until = now() + 100000000;
    while (!ready(&amd)) {
        if (now() >= until)
            return false;
        pause_cpu();
    }
    regs[TAIL / 8] = 2 * sizeof *commands;
    while (*(volatile uint64_t *)(direct + completion_pa) != 1 || regs[HEAD / 8] != 2 * sizeof *commands) {
        if (now() >= until)
            return false;
        pause_cpu();
    }
    return true;
}

bool amd_init(uintptr_t direct, const struct remap_plan *plan, uint64_t pages)
{
    regs = (volatile uint64_t *)(direct + plan->address);
    if (!pages || plan->ioapic > UINT16_MAX || (regs[CONTROL / 8] & (ENABLE | COMMAND_ENABLE)) ||
        !(regs[FEATURES / 8] & INVALIDATE_ALL) || (regs[EXCLUSION / 8] & ENABLE))
        return true;
    entries = (struct device_entry *)(direct + pages);
    table_pa = pages;
    queue_pa = pages + TABLE_PAGES * PAGE_SIZE;
    completion_pa = queue_pa + PAGE_SIZE;
    prepare_entries(direct, plan);
    if (!iommu_prepare(true) || !start_unit(direct, plan->flags))
        return false;
    amd = (struct iommu){
        .direct = direct, .levels = 3, .amd = true, .leaf_flags = FORCE_COHERENT,
        .queue = (struct descriptor *)(direct + queue_pa), .tail = 2, .completion = completion_pa,
        .head = regs + HEAD / 8, .doorbell = regs + TAIL / 8, .ready = ready, .publish = publish,
    };
    iommu_install(&amd, 0, 65536);
    return true;
}
