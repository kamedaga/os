#include "local.h"
#include "iommu.h"

enum { MSIX_MASK = 1 << 14, MSIX_ENABLE = 1 << 15 };
static bool draining;

static bool irq_range(struct pci_function *p, unsigned at, uint64_t bytes, struct pacha_range *r)
{
    unsigned value = config_read(p, at, 4), index = value & 7;
    if (index >= 6)
        return false;
    struct pacha_resource *bar = &p->slot.bars[index];
    uint32_t offset = value & ~7u;
    if (bar->kind != PACHA_MMIO_BAR || !device_contains(0, bar->bytes, offset, bytes))
        return false;
    r->address = bar->start + offset;
    r->bytes = bytes;
    bar->attributes |= PACHA_KERNEL_PAGES;
    return true;
}

bool pci_irq_info(struct pci_function *p)
{
    if (!p->msix)
        return true;
    /* MSI-Xを使わない構成でも表とPBAのページは渡さない。BIRが不正なら
     * 保護すべき範囲そのものを確定できないので装置の取得を拒否する。 */
    struct device_slot *s = &p->slot;
    s->entries = 1 + (config_read(p, p->msix + 2, 2) & 0x7ff);
    if (!irq_range(p, p->msix + 4, 16 * s->entries, &s->table) ||
        !irq_range(p, p->msix + 8, 8 * ((s->entries + 63) / 64), &s->pending))
        return false;
    return s->table.address + s->table.bytes <= s->pending.address ||
           s->pending.address + s->pending.bytes <= s->table.address;
}

static bool msi_switch(struct pci_function *p, uint32_t address)
{
    unsigned at = p->msi;
    uint16_t flags = config_read(p, at + 2, 2) & ~0x71;
    unsigned data = at + ((flags & MSI_64) ? 12 : 8);
    config_write(p, at + 2, 2, flags);
    if (config_read(p, at + 2, 2) & 1)
        return false;
    /* 送信先は常にカーネルが選んだ単一のIRTE。下位データで別の項目を選ばせない。 */
    config_write(p, at + 4, 4, address);
    if (flags & MSI_64)
        config_write(p, at + 8, 4, 0);
    config_write(p, data, 2, 0);
    if (flags & MSI_MASK)
        config_write(p, data + 4, 4, address ? ~1u : UINT32_MAX);
    if (address) {
        if (config_read(p, at + 4, 4) != address || config_read(p, data, 2) ||
            ((flags & MSI_64) && config_read(p, at + 8, 4)))
            return false;
        config_write(p, at + 2, 2, flags | 1);
    }
    return (config_read(p, at + 2, 2) & 0x71) == (address ? 1u : 0u);
}

/* 8バイト境界の表では一項目がページを跨ぎ得る。各ワードを窓の内側に収める。 */
static uint32_t table_word(uint64_t pa, uint32_t value)
{
    volatile uint32_t *ptr = pci_page(pa);
    *ptr = value;
    return *ptr;
}

static bool msix_switch(struct pci_function *p, unsigned index, uint32_t address)
{
    unsigned at = p->msix + 2;
    uint16_t flags = config_read(p, at, 2) & 0x7ff;
    config_write(p, at, 2, flags | MSIX_MASK);
    if ((config_read(p, at, 2) & (MSIX_ENABLE | MSIX_MASK)) != MSIX_MASK)
        return false;
    uint64_t base = p->slot.table.address;
    uint64_t entry = base + 16 * index;
    bool ok = true;
    if (address) {
        for (unsigned i = 0; i < p->slot.entries; ++i)
            if (!(table_word(base + 16 * i + 12, 1) & 1))
                ok = false;
        volatile uint32_t *pba = pci_page(p->slot.pending.address + 4 * (index / 32));
        if (*pba & (1u << (index % 32)))
            ok = false;
    } else {
        ok = table_word(entry + 12, 1) & 1;
    }
    if (table_word(entry, address) != address || table_word(entry + 4, 0) || table_word(entry + 8, 0))
        ok = false;
    if (address && ok && (table_word(entry + 12, 0) & 1))
        ok = false;
    pci_page(0);
    if (!ok)
        return false;
    if (address) {
        config_write(p, at, 2, flags | MSIX_ENABLE);
        return (config_read(p, at, 2) & (MSIX_ENABLE | MSIX_MASK)) == MSIX_ENABLE;
    }
    return true;
}

bool pci_drained(struct device_slot *s)
{
    struct pci_function *p = (struct pci_function *)s;
    if (p->retiring)
        kick(&boot_runtime()->scheduler->cpus[0]);
    return !p->retiring && !p->blocked;
}

int pci_mask(struct device_slot *s, uint64_t line)
{
    struct pci_function *p = (struct pci_function *)s;
    /* 先に割込み用の送信許可を外す。完了を確認できなければHeldへ移し、
     * 経路のFDが閉じても同じ発行元を別の所有者へ渡さない。 */
    p->message = p->level = false;
    bool ok = pci_apply(p);
    if (line == PACHA_INTX) {
        ok &= ioapic_pci(p->gsi, PCI_VECTOR + p->index, PIN_MASK);
    } else if (line == PACHA_MSI) {
        ok &= msi_switch(p, 0);
    } else {
        ok &= msix_switch(p, line >> 32, 0);
    }
    if (!p->dma_on && pci_pending(p))
        ok = false;
    /* 配送先のCPU自身がIRR/ISRを確認する。編集区間内で他CPUの応答を待たない。 */
    p->retiring = true;
    __atomic_store_n(&draining, true, __ATOMIC_RELEASE);
    kick(&boot_runtime()->scheduler->cpus[0]);
    return ok ? OK : IO;
}

/* MSIとMSI-Xは一つの発行元に一つのベクタを割り当てる。装置の
 * データ語は両方式で0に固定し、変換器の違いは起動時の接続に閉じる。 */
void pci_messages(struct pci_function *p, uint32_t address, struct iommu *unit)
{
    p->msi_address = address;
    p->iommu = unit;
    if (p->msi)
        p->slot.modes |= PACHA_MSI;
    if (p->msix)
        p->slot.modes |= PACHA_MSIX;
}

int pci_route(struct device_slot *s, uint64_t line)
{
    struct pci_function *p = (struct pci_function *)s;
    if (line == PACHA_INTX) {
        __atomic_store_n(&p->intx, true, __ATOMIC_RELEASE);
        p->level = true;
        if (ioapic_pci(p->gsi, PCI_VECTOR + p->index, PIN_ROUTE) && pci_apply(p))
            return OK;
    } else {
        if (!p->msi_address || !p->iommu || !p->iommu->ready(p->iommu))
            return DENIED;
        uint32_t address = p->msi_address;
        bool ok = line == PACHA_MSI ? msi_switch(p, address) : msix_switch(p, line >> 32, address);
        p->message = ok;
        if (ok && pci_apply(p))
            return OK;
    }
    if (pci_mask(s, line))
        s->held = true;
    return IO;
}

int pci_resume(struct device_slot *s)
{
    struct pci_function *p = (struct pci_function *)s;
    return ioapic_pci(p->gsi, PCI_VECTOR + p->index, PIN_ROUTE) ? OK : IO;
}

bool pci_interrupt(unsigned vector)
{
    unsigned i = vector - PCI_VECTOR;
    if (i >= pci_bus.count)
        return false;
    struct pci_function *p = &functions[i];
    /* レベル入力をEOI前に止める。ここではSlab上のFDやIPC端点を辿らない。 */
    if (__atomic_load_n(&p->intx, __ATOMIC_ACQUIRE) &&
        !ioapic_pci(p->gsi, vector, PIN_MASK))
        user_stop(IO);
    device_raise(&pci_bus, i);
    return true;
}

bool pci_service_pending(void)
{
    return __atomic_load_n(&pci_bus.pending, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&draining, __ATOMIC_ACQUIRE);
}

void pci_service(void)
{
    if (!pci_service_pending())
        return;
    edit_begin(&graph);
    if (__atomic_exchange_n(&draining, false, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < pci_bus.count; ++i) {
            struct pci_function *p = &functions[i];
            if (p->retiring) {
                bool intx = __atomic_load_n(&p->intx, __ATOMIC_ACQUIRE);
                p->retiring = (intx && !ioapic_pci(p->gsi, PCI_VECTOR + i, PIN_DRAINED)) ||
                              apic_pending(PCI_VECTOR + i);
                if (p->retiring)
                    __atomic_store_n(&draining, true, __ATOMIC_RELEASE);
                else
                    __atomic_store_n(&p->intx, false, __ATOMIC_RELEASE);
            }
        }
    }
    device_deliver(&pci_bus);
    check_observers();
    edit_end(&graph);
    flush_kicks();
}
