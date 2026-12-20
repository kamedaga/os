#include "pci.h"

static bool bar_mask(struct pci_function *p, unsigned i, bool wide, uint64_t *mask)
{
    /* 64ビットBARは上下を同時に調べる。復元を確認する前にはデコードを戻さない。 */
    unsigned at = 0x10 + 4 * i;
    config_write(p, at, 4, UINT32_MAX);
    if (wide)
        config_write(p, at + 4, 4, UINT32_MAX);
    *mask = config_read(p, at, 4);
    if (wide) {
        *mask |= (uint64_t)config_read(p, at + 4, 4) << 32;
        config_write(p, at + 4, 4, p->assigned[i + 1]);
    }
    config_write(p, at, 4, p->assigned[i]);
    if (config_read(p, at, 4) != p->assigned[i] ||
        (wide && config_read(p, at + 4, 4) != p->assigned[i + 1])) {
        p->slot.held = true;
        return false;
    }
    return true;
}

static bool record_bar(struct pci_function *p, unsigned i, bool wide, uint64_t mask)
{
    uint32_t lo = p->assigned[i], hi = wide ? p->assigned[i + 1] : 0;
    bool port = lo & 1;
    uint32_t bits = port ? 3 : 15;
    uint64_t base = ((uint64_t)hi << 32) | (lo & ~bits);
    mask &= ~(uint64_t)bits;
    if (!mask && !base && !lo)
        return true;
    if (port && !(mask >> 16))
        mask |= 0xffff0000u;
    uint64_t size = wide ? -mask : (uint32_t)-mask;
    if (!base || !size || (size & (size - 1)) || (base & (size - 1)))
        return false;
    /* 低位ポートには割込み制御器、タイマーと設定空間の選択レジスタがある。 */
    if (port ? !device_contains(0x1000, 0xf000, base, size) : !pci_bar_valid(base, size))
        return false;
    p->slot.bars[i] = (struct pacha_resource){
        .id = i, .kind = port ? PACHA_IO_BAR : PACHA_MMIO_BAR, .start = base, .bytes = size,
        .attributes = (wide ? PACHA_BAR_64 : 0) | (!port && (lo & 8) ? PACHA_PREFETCH : 0),
    };
    p->command |= port ? PCI_IO : PCI_MEM;
    return true;
}

/* 呼出元がBMEとデコードを停止済み。上位語は次のBARとして解釈しない。 */
bool pci_bars(struct pci_function *p)
{
    for (unsigned i = 0; i < 6; ++i) {
        unsigned at = 0x10 + 4 * i;
        uint32_t lo = config_read(p, at, 4);
        bool port = lo & 1, wide = !port && (lo & 6) == 4;
        if ((!port && (lo & 2)) || (wide && i == 5))
            return false;
        p->assigned[i] = lo;
        if (wide)
            p->assigned[i + 1] = config_read(p, at + 4, 4);
        uint64_t mask;
        if (!bar_mask(p, i, wide, &mask) || !record_bar(p, i, wide, mask))
            return false;
        if (wide)
            ++i;
    }
    return p->command & (PCI_IO | PCI_MEM);
}
