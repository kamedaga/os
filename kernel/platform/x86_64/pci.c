#include "pci.h"

struct ecam_window { uint64_t base; uint16_t segment; uint8_t first, last; };
struct pci_function functions[DEVICE_SLOTS];

/* IFを落とした起動処理または編集区間でのみ呼ぶ。CF8の選択からCFCの操作までを
 * 不可分にする。幅を広げて読み直すと、隣接するW1Cの状態ビットを消してしまう。 */
static uint32_t read_port(uint16_t port, unsigned width)
{
    uint32_t v;
    if (width == 1)
        __asm__ volatile("inb %w1, %b0" : "=a"(v) : "d"(port) : "memory");
    else if (width == 2)
        __asm__ volatile("inw %w1, %w0" : "=a"(v) : "d"(port) : "memory");
    else
        __asm__ volatile("inl %w1, %0" : "=a"(v) : "d"(port) : "memory");
    return width == 1 ? (uint8_t)v : width == 2 ? (uint16_t)v : v;
}

static void write_port(uint16_t port, unsigned width, uint32_t value)
{
    if (width == 1)
        __asm__ volatile("outb %b0, %w1" : : "a"(value), "d"(port) : "memory");
    else if (width == 2)
        __asm__ volatile("outw %w0, %w1" : : "a"(value), "d"(port) : "memory");
    else
        __asm__ volatile("outl %0, %w1" : : "a"(value), "d"(port) : "memory");
}

static uint16_t select_port(struct pci_function *p, unsigned at)
{
    write_port(0xcf8, 4, 0x80000000u | ((uint32_t)p->slot.info.id << 8) | (at & 0xfc));
    return 0xcfc + (at & 3);
}

uint32_t config_read(struct pci_function *p, unsigned at, unsigned width)
{
    if (!p->ecam)
        return read_port(select_port(p, at), width);
    uintptr_t addr = p->ecam + at;
    if (width == 1)
        return *(volatile uint8_t *)addr;
    if (width == 2)
        return *(volatile uint16_t *)addr;
    return *(volatile uint32_t *)addr;
}

void config_write(struct pci_function *p, unsigned at, unsigned width, uint32_t value)
{
    if (!p->ecam)
        write_port(select_port(p, at), width, value);
    else if (width == 1)
        *(volatile uint8_t *)(p->ecam + at) = value;
    else if (width == 2)
        *(volatile uint16_t *)(p->ecam + at) = value;
    else
        *(volatile uint32_t *)(p->ecam + at) = value;
}

bool pci_command(struct pci_function *p, uint16_t value)
{
    config_write(p, 4, 2, value);
    return config_read(p, 4, 2) == value;
}

bool pci_apply(struct pci_function *p)
{
    /* MSIとDMAは同じBMEを使う。切替中は両方を遮断し、変換無効化の確認後に
     * 各利用者の要求から再計算する。IRQの停止だけでDMAを中断しない。 */
    uint16_t command = p->command;
    if (p->level)
        command &= ~PCI_NO_INTX;
    if (!p->blocked && (p->message || p->dma_on))
        command |= PCI_MASTER;
    return pci_command(p, command);
}

static bool capabilities(struct pci_function *p)
{
    if (!(config_read(p, 6, 2) & 16))
        return true;
    uint64_t seen = 0;
    for (unsigned at = config_read(p, 0x34, 1); at; at = config_read(p, at + 1, 1)) {
        if (at < 0x40 || (at & 3) || (seen & (UINT64_C(1) << (at / 4))))
            return false;
        seen |= UINT64_C(1) << (at / 4);
        uint16_t flags = config_read(p, at + 2, 2);
        switch (config_read(p, at, 1)) {
        case 0x05:
            if (p->msi || !pci_msi_valid(at, flags))
                return false;
            p->msi = at;
            break;
        case 0x10:
            if (p->pcie || at > 0xf4)
                return false;
            p->pcie = at;
            break;
        case 0x11:
            if (p->msix || at > 0xf4 || (flags & 0x8000))
                return false;
            p->msix = at;
            break;
        }
    }
    return true;
}

static void probe(struct pci_function *p, uint8_t header)
{
    unsigned type = p->slot.info.attributes >> 24;
    p->pin = config_read(p, 0x3d, 1);
    if ((header & 0x7f) > 1 || !capabilities(p)) {
        /* 途中まで読めたPCIe能力を直結ポートの認定に流用しない。 */
        p->pcie = 0;
        return;
    }
    if (p->pcie && p->ecam)
        p->slot.info.bytes = 4096;
    /* RAMコントローラはUSBなどと同じスロットに存在し得る。停止中かを調べる
     * だけに留め、そのBARを通常の装置レジスタとして委譲しない。 */
    p->passive = !(header & 0x7f) && type == 5;
    /* VGAのレガシー領域はBARの検査だけでは隔離できない。表示装置では
     * 非VGAのVirtIO GPUだけを通常のBAR・割込み・DMA検査へ進める。 */
    bool virtio_gpu = p->slot.info.start == 0x10501af4 && p->slot.info.attributes >> 16 == 0x0380;
    uint64_t id = p->slot.info.id;
    bool controller = type == 1 || type == 2 || p->slot.info.attributes >> 16 == 0x0c03;
    if ((header & 0x7f) || (type == 3 && !virtio_gpu) || type == 5 || type == 6 || type == 8 ||
        (id >= 25 * 8 && id < 256 && !controller) || (config_read(p, 0x30, 4) & 1))
        return;
    /* ExitBootServices後もファームウェアが有効ビットを残す場合がある。
     * 新しい転送を遮断してから未完了分を確認する。旧バスマスタ権は復元しない。 */
    uint16_t command = config_read(p, 4, 2), old = command & ~PCI_MASTER;
    if (command != old && !pci_command(p, old)) {
        p->slot.held = true;
        return;
    }
    /* 起動中のBSPだけが列挙しており、編集ロックはまだ取っていない。
     * 応答の遅い装置でも待つのは100msまで。未完了ならBARには触れない。 */
    uint64_t deadline = now() + 100000000;
    while (pci_pending(p)) {
        if (now() >= deadline) {
            p->slot.held = true;
            return;
        }
        pause_cpu();
    }
    uint16_t disabled = (old & ~(PCI_IO | PCI_MEM)) | PCI_NO_INTX;
    if (!pci_command(p, disabled)) {
        if (!pci_command(p, old))
            p->slot.held = true;
        return;
    }
    p->command = disabled;
    p->usable = pci_bars(p) && pci_irq_info(p);
    if (!p->slot.held && !pci_command(p, old)) {
        p->slot.held = true;
        p->usable = false;
    }
}

static int scan_bus(uintptr_t ecam, uint16_t segment, unsigned bus)
{
    for (unsigned dev = 0; dev < 32; ++dev) {
        unsigned count = 1;
        for (unsigned fn = 0; fn < count; ++fn) {
            unsigned bdf = (bus << 8) | (dev << 3) | fn;
            struct pci_function probe_id = { .ecam = ecam ? ecam + ((uintptr_t)bdf << 12) : 0 };
            probe_id.slot.info.id = ((uint32_t)segment << 16) | bdf;
            uint32_t id = config_read(&probe_id, 0, 4);
            if ((uint16_t)id == 0xffff || !(uint16_t)id)
                continue;
            if (pci_bus.count == DEVICE_SLOTS)
                return LIMIT;
            unsigned index = pci_bus.count++;
            struct pci_function *p = &functions[index];
            *p = probe_id;
            pci_bus.slots[index] = &p->slot;
            p->index = index;
            p->slot.info.kind = PACHA_PCI;
            p->slot.info.start = id;
            p->slot.info.bytes = 256;
            p->slot.info.attributes = config_read(p, 8, 4);
            uint8_t header = config_read(p, 0xe, 1);
            if (!fn && (header & 0x80))
                count = 8;
            probe(p, header);
        }
    }
    return OK;
}

void install_keyboard(void)
{
    /* PCIのsegment:BDFは32ビット。別の番号空間で同じ所有権管理に載せる。 */
    static struct device_slot keyboard = {
        .info = {.kind = PACHA_I8042, .id = UINT64_C(1) << 32},
        .bars = {{.kind = PACHA_IO_BAR, .start = 0x60, .bytes = 1},
                 {.id = 1, .kind = PACHA_IO_BAR, .start = 0x64, .bytes = 1}},
    };
    pci_bus.keyboard = &keyboard;
}

static int acquire_device(struct device_slot *s)
{
    if (s == pci_bus.keyboard)
        return OK;
    struct pci_function *p = (struct pci_function *)s;
    if (!p->usable)
        return DENIED;
    int error = pci_exclusive(p);
    if (error)
        return error;
    /* 検査したBARの外をデコードさせない。起動後の再配置は扱わず、変化があれば隔離する。 */
    for (unsigned i = 0; i < 6; ++i) {
        if (config_read(p, 0x10 + 4 * i, 4) != p->assigned[i]) {
            s->held = true;
            return IO;
        }
    }
    if (config_read(p, 0, 4) != s->info.start || !pci_command(p, p->command)) {
        s->held = true;
        return IO;
    }
    return OK;
}

static int release_device(struct device_slot *s)
{
    if (s == pci_bus.keyboard)
        return OK;
    struct pci_function *p = (struct pci_function *)s;
    if (!pci_command(p, p->command & ~(PCI_IO | PCI_MEM)) || pci_pending(p))
        return IO;
    return s->held ? IO : OK;
}

static int access(struct device_slot *s, const struct pacha_access *a, uint64_t *value)
{
    struct pci_function *p = (struct pci_function *)s;
    if (a->space == PACHA_PCI_CONFIG)
        *value = config_read(p, a->offset, a->width);
    else if (a->write)
        write_port(a->offset, a->width, a->value);
    else
        *value = read_port(a->offset, a->width);
    return OK;
}

static const struct device_ops ops = {
    .claim = acquire_device, .release = release_device, .access = access,
    .drained = pci_drained, .route = pci_route, .mask = pci_mask, .resume = pci_resume,
};
struct device_bus pci_bus = { .ops = &ops };

static bool conflicts(const struct pacha_resource *a, const struct pacha_resource *b)
{
    return a->bytes && b->bytes && a->kind == b->kind &&
           a->start < b->start + b->bytes && b->start < a->start + a->bytes;
}

static void assign_routes(bool q35)
{
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        p->gsi = pci_root_gsi(p->slot.info.id, p->pin, q35);
    }
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        bool unique = p->gsi != 0;
        for (unsigned j = 0; j < pci_bus.count; ++j) {
            struct pci_function *other = &functions[j];
            if (i != j && p->gsi == other->gsi)
                unique = false;
            for (unsigned a = 0; a < 6; ++a)
                for (unsigned b = 0; b < 6; ++b)
                    if ((i != j || a != b) && conflicts(&p->slot.bars[a], &other->slot.bars[b]))
                        p->usable = false;
        }
        if (unique && ioapic_pci(p->gsi, PCI_VECTOR + i, PIN_DRAINED))
            p->slot.modes |= PACHA_INTX;
    }
}

int pci_init(uintptr_t direct, const struct ecam_window *windows, unsigned count,
             const struct remap_plan *plans, unsigned units, uint64_t pages)
{
    if (units > MAX_REMAPPERS)
        return LIMIT;
    for (unsigned i = 0; i < (count ? count : 1); ++i) {
        unsigned first = count ? windows[i].first : 0;
        unsigned last = count ? windows[i].last : 255;
        uintptr_t base = count ? direct + windows[i].base : 0;
        for (unsigned bus = first; bus <= last; ++bus) {
            int error = scan_bus(base, count ? windows[i].segment : 0, bus);
            if (error)
                return error;
        }
    }
    bool host = false, lpc = false;
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pacha_resource *info = &functions[i].slot.info;
        host |= info->id == 0 && info->start == 0x29c08086;
        lpc |= info->id == 31 * 8 && info->start == 0x29188086;
    }
    /* Q35の機種情報が決めるのはINTxの配線だけ。DMAの担当はDMAR/IVRSに従う。 */
    assign_routes(host && lpc);
    pci_isolation(plans, units);
    for (unsigned i = 0; i < units; ++i) {
        bool ok = plans[i].amd ? units == 1 && amd_init(direct, &plans[i], pages) :
                  remap_init(direct, &plans[i], pages + i * 5 * PAGE_SIZE, i);
        if (!ok)
            return IO;
    }
    for (unsigned i = 0; i < pci_bus.count; ++i)
        if (!remap_intx_ready(i))
            functions[i].slot.modes &= ~(uint32_t)PACHA_INTX;
    return pci_bus.count;
}
