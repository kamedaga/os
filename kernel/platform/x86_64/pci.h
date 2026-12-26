#ifndef PACHA_X86_PCI_H
#define PACHA_X86_PCI_H
#include "device.h"
#include "hardware.h"

/* バス上の機能番号と割込み先の添字を分ける。ベクタは起動後に他装置へ渡さない。 */
enum { PCI_VECTOR = 0x50, PCI_IO = 1, PCI_MEM = 2, PCI_MASTER = 4, PCI_NO_INTX = 0x400 };
enum { MSI_64 = 1 << 7, MSI_MASK = 1 << 8 };
_Static_assert(PCI_VECTOR + DEVICE_SLOTS <= IRQ_CLOCK, "PCI vectors overlap the clock");
/* remapper.zigの起動情報。要求元の判定は解析側のpci_coveredに集約する。 */
struct special_source { uint16_t id; uint8_t settings, kind; };
struct remap_plan {
    uint64_t address, sources[4], secondary[4], ports[4];
    uint32_t ioapic;
    bool amd;
    uint8_t flags;
    uint16_t count;
    struct special_source specials[32];
};
_Static_assert(sizeof(struct remap_plan) == 240, "Invalid IOMMU boot plan");
enum { MAX_REMAPPERS = 16 };
struct pci_function {
    struct device_slot slot;
    uintptr_t ecam;
    struct pci_function *port;
    unsigned index;
    uint32_t assigned[6], msi_address;
    struct iommu *iommu;
    unsigned unit_index;
    uint16_t command, acs, domain_id;
    uint8_t msi, msix, pcie, gsi, pin;
    bool usable, retiring, intx, passive, covered;
    bool level, message, dma_on, blocked;
    uint64_t completed, stop_deadline;
    const char *dma_failure;
};
extern struct device_bus pci_bus;
extern struct pci_function functions[DEVICE_SLOTS];
uint32_t config_read(struct pci_function *, unsigned offset, unsigned width);
void config_write(struct pci_function *, unsigned offset, unsigned width, uint32_t value);
static inline bool pci_pending(struct pci_function *p)
{
    return p->pcie && (config_read(p, p->pcie + 10, 2) & (1 << 5));
}

static inline bool pci_msi_valid(unsigned at, unsigned flags)
{
    /* 32/64ビットと個別マスクの有無で必要な長さが異なる。既存の経路を
     * 上書きせず、単一メッセージへ設定可能な能力だけを受け取る。 */
    unsigned bytes = 12 + ((flags & MSI_64) ? 4 : 0) + ((flags & MSI_MASK) ? 8 : 0);
    return !(flags & 1) && (flags & 14) <= 10 && at <= 256 - bytes;
}
bool pci_command(struct pci_function *, uint16_t value);
bool pci_apply(struct pci_function *);
uint8_t pci_root_gsi(uint64_t id, uint8_t pin, bool q35);
uint32_t dmar_io_source(uint64_t address, uint8_t controller);
uint32_t ioapic_source(uint64_t address, uint8_t gsi);
bool pci_covered(const struct remap_plan *, uint16_t id, bool bridge);
void pci_isolation(const struct remap_plan *, unsigned count);
int pci_exclusive(struct pci_function *);
bool pci_bar_valid(uint64_t start, uint64_t bytes);
bool pci_bars(struct pci_function *);
volatile uint32_t *pci_page(uint64_t physical);
bool pci_irq_info(struct pci_function *);
int pci_route(struct device_slot *, uint64_t line);
int pci_mask(struct device_slot *, uint64_t line);
int pci_resume(struct device_slot *);
bool pci_interrupt(unsigned vector);
bool pci_service_pending(void);
void pci_service(void);
bool pci_drained(struct device_slot *);
bool remap_init(uintptr_t direct, const struct remap_plan *, uint64_t pages, unsigned index);
bool remap_ready(void);
bool remap_intx_ready(unsigned index);
bool remap_destination(unsigned index, uint32_t *dest);
void pci_messages(struct pci_function *, uint32_t address, struct iommu *);
bool amd_init(uintptr_t direct, const struct remap_plan *, uint64_t pages);
enum pin_action { PIN_MASK, PIN_ROUTE, PIN_DRAINED };
bool ioapic_pci(unsigned gsi, unsigned vector, enum pin_action action);
bool apic_pending(unsigned vector);
#endif
