#include "pci.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* PCI設定空間だけを置き換え、列挙後の判定と取得時の書込みを実装と共有する。 */
struct pci_function functions[DEVICE_SLOTS];
struct device_bus pci_bus;
static uint8_t config[4][4096];
static unsigned excluded, writes;
static bool readonly;
static struct remap_plan plans[2];
static unsigned second, duplicate;

bool pci_covered(const struct remap_plan *plan, uint16_t id, bool bridge)
{
    assert(bridge == (id == 0x30));
    if (id == excluded)
        return false;
    if (id >= 256 || id == duplicate)
        return true;
    return (plan == &plans[1]) == (id == second);
}

uint32_t config_read(struct pci_function *p, unsigned at, unsigned width)
{
    uint32_t value = 0;
    assert(p->index < 4 && width <= 4 && at <= 4096 - width);
    memcpy(&value, &config[p->index][at], width);
    return value;
}

void config_write(struct pci_function *p, unsigned at, unsigned width, uint32_t value)
{
    assert(p->index < 4 && width <= 4 && at <= 4096 - width);
    ++writes;
    if (!readonly)
        memcpy(&config[p->index][at], &value, width);
}

static void reset(void)
{
    pci_bus.count = 0;
    memset(config, 0, sizeof config);
    excluded = second = duplicate = UINT32_MAX;
    readonly = false;
}

static struct pci_function *add(unsigned bdf, uint32_t id, unsigned class)
{
    unsigned i = pci_bus.count++;
    struct pci_function *p = &functions[i];
    *p = (struct pci_function){.index = i, .ecam = (uintptr_t)config[i], .usable = true};
    p->slot.info = (struct pacha_resource){.id = bdf, .start = id, .attributes = class << 16};
    config_write(p, 0, 4, id);
    return p;
}

static void function_group(void)
{
    /* NECの00:14.0と00:14.2。SRAM機能を公開せず、USBだけを動かせる。 */
    reset();
    struct pci_function *usb = add(0xa0, 0xa0ed8086, 0x0c03);
    struct pci_function *ram = add(0xa2, 0xa0ef8086, 0x0500);
    ram->usable = false;
    ram->passive = true;
    pci_isolation(plans, 1);
    assert(usb->domain_id && !ram->domain_id && !pci_exclusive(usb));
    config_write(ram, 4, 2, PCI_MASTER);
    assert(pci_exclusive(usb) == IO);
    pci_isolation(plans, 1);
    assert(!usb->domain_id);
    config_write(ram, 4, 2, 0);
    excluded = 0xa2;
    pci_isolation(plans, 1);
    assert(!usb->domain_id);

    /* 兄弟がどちらも独立して取得可能でも、同じ時点には一方だけ。 */
    reset();
    struct pci_function *a = add(0x68, 0x9a138086, 0x0c03);
    struct pci_function *b = add(0x6a, 0x9a1b8086, 0x0c03);
    pci_isolation(plans, 1);
    struct device owner;
    a->slot.owner = &owner;
    assert(a->domain_id == 1 && b->domain_id == 2 && pci_exclusive(b) == BUSY);
    a->slot.owner = NULL;
    assert(!pci_exclusive(b));
}

static struct pci_function *port_fixture(void)
{
    reset();
    struct pci_function *port = add(0x30, 0x9a098086, 0x0604);
    struct pci_function *nvme = add(0x100, 0xa80a144d, 0x0108);
    port->usable = false;
    port->pcie = nvme->pcie = 0x40;
    config_write(port, 0x18, 4, 0x00030100);
    config_write(port, 0x42, 2, 4 << 4);
    config_write(port, 0x100, 4, 0x1000d);
    config_write(port, 0x104, 2, 0x5f);
    config_write(port, 0x106, 2, 0x40);
    config_write(nvme, 0x48, 2, 0x810);
    return nvme;
}

static void root_port(void)
{
    /* 予約されたバス番号の余白は許す。別経路や多機能の存在は許さない。 */
    struct pci_function *p = port_fixture();
    pci_isolation(plans, 1);
    assert(p->domain_id == 1 && p->port == &functions[0]);
    writes = 0;
    assert(!pci_exclusive(p) && !writes);
    p->slot.modes = PACHA_MSIX;
    readonly = true;
    assert(pci_exclusive(p) == IO);
    readonly = false;
    assert(!pci_exclusive(p));
    assert(config_read(p->port, 0x106, 2) == 0x1f && config_read(p, 0x48, 2) == 0x10);
    writes = 0;
    assert(!pci_exclusive(p) && !writes);
    config_write(p->port, 0x19, 1, 2);
    assert(pci_exclusive(p) == IO);

    p = port_fixture();
    excluded = 0x30;
    pci_isolation(plans, 1);
    assert(!p->domain_id);
    p = port_fixture();
    config_write(&functions[0], 0x104, 2, 0x1b);
    pci_isolation(plans, 1);
    assert(!p->domain_id);
    p = port_fixture();
    config_write(p, 0x0e, 1, 0x80);
    pci_isolation(plans, 1);
    assert(!p->domain_id);
    p = port_fixture();
    add(0x108, 0x12348086, 0x0200);
    pci_isolation(plans, 1);
    assert(!p->domain_id);
    p = port_fixture();
    config_write(p, 0x4a, 2, 32);
    pci_isolation(plans, 1);
    assert(!p->domain_id);
}

static void capabilities(void)
{
    assert(pci_msi_valid(0xf4, 10) && pci_msi_valid(0xf0, MSI_64));
    assert(pci_msi_valid(0xec, MSI_MASK) && pci_msi_valid(0xe8, MSI_MASK | MSI_64));
    assert(!pci_msi_valid(0xf4, MSI_64) && !pci_msi_valid(0xec, MSI_MASK | MSI_64));
    assert(!pci_msi_valid(0x50, 1) && !pci_msi_valid(0x50, 12));
    const struct { unsigned id, offset, mask; } caps[] = {
        {0xf, 6, 0x8000}, {0x10, 8, 1}, {0x13, 4, 1}, {0x1b, 6, 1},
    };
    for (unsigned i = 0; i < sizeof caps / sizeof *caps; ++i) {
        for (unsigned on = 0; on <= 1; ++on) {
            struct pci_function *p = port_fixture();
            config_write(p, 0x100, 4, 0x10000 | caps[i].id);
            config_write(p, 0x100 + caps[i].offset, 2, on * caps[i].mask);
            pci_isolation(plans, 1);
            assert(p->domain_id == !on);
        }
    }
    struct pci_function *p = port_fixture();
    config_write(p, 0x100, 4, (0x100u << 20) | 0x10001);
    pci_isolation(plans, 1);
    assert(!p->domain_id);
}

static void ownership(void)
{
    reset();
    struct pci_function *a = add(0x20, 1, 0x0200);
    struct pci_function *b = add(0x28, 2, 0x0200);
    second = 0x28;
    pci_isolation(plans, 2);
    assert(a->unit_index == 0 && b->unit_index == 1);
    assert(a->domain_id == 1 && b->domain_id == 1);
    duplicate = 0x20;
    pci_isolation(plans, 2);
    assert(!a->domain_id && b->domain_id == 1);

    reset();
    a = add(0x20, 1, 0x0200);
    b = add(0x21, 2, 0x0200);
    second = 0x21;
    pci_isolation(plans, 2);
    assert(!a->domain_id && !b->domain_id);

    /* 両方の表に二次バス候補があっても、上流の担当以外には割り当てない。 */
    struct pci_function *endpoint = port_fixture();
    second = 0x30;
    pci_isolation(plans, 2);
    assert(endpoint->domain_id == 1 && endpoint->unit_index == 1);
    endpoint = port_fixture();
    duplicate = 0x30;
    pci_isolation(plans, 2);
    assert(!endpoint->domain_id);
}

int main(void)
{
    function_group();
    root_port();
    capabilities();
    ownership();
    puts("Phase 9 PCI function, ACS and capability tests passed");
    return 0;
}
