#include "pci.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* 全ビット1の書込み中だけサイズマスクを返す。上下語の復元順も記録する。 */
static uint32_t words[6], masks[6];
static unsigned writes[12], count, stuck;
static struct pci_function device;

static void reset(void)
{
    memset(words, 0, sizeof words);
    memset(masks, 0, sizeof masks);
    device = (struct pci_function){.command = PCI_NO_INTX};
    count = 0;
    stuck = 6;
}

uint32_t config_read(struct pci_function *p, unsigned at, unsigned width)
{
    assert(p == &device && width == 4 && at >= 0x10 && at < 0x28 && !(at & 3));
    unsigned i = (at - 0x10) / 4;
    return words[i] == UINT32_MAX ? masks[i] : words[i];
}

void config_write(struct pci_function *p, unsigned at, unsigned width, uint32_t value)
{
    unsigned i = (at - 0x10) / 4;
    assert(p == &device && width == 4 && i < 6 && count < 12);
    writes[count++] = i;
    if (i != stuck || value == UINT32_MAX)
        words[i] = value;
}

bool device_contains(uint64_t base, uint64_t bytes, uint64_t address, uint64_t size)
{
    assert(base == 0x1000 && bytes == 0xf000);
    return address >= base && address + size <= base + bytes;
}

bool pci_bar_valid(uint64_t base, uint64_t bytes)
{
    return base >= 0x100000 && bytes <= 0x100000;
}

static void nec(void)
{
    reset();
    words[0] = 0x3d160004;
    words[1] = 0x60;
    masks[0] = 0xffff0004;
    masks[1] = UINT32_MAX;
}

int main(void)
{
    nec();
    words[2] = 0x8001;
    masks[2] = 0xffc1;
    assert(pci_bars(&device) && count == 12);
    assert(!memcmp(words, device.assigned, sizeof words));
    assert(writes[0] == 0 && writes[1] == 1 && writes[2] == 1 && writes[3] == 0);
    const struct pacha_resource *r = device.slot.bars;
    assert(r[0].start == UINT64_C(0x603d160000) && r[0].bytes == 0x10000);
    assert(r[0].attributes == PACHA_BAR_64 && !r[1].bytes);
    assert(r[2].kind == PACHA_IO_BAR && r[2].start == 0x8000 && r[2].bytes == 64);
    assert(device.command == (PCI_NO_INTX | PCI_IO | PCI_MEM));
    nec();
    stuck = 1;
    assert(!pci_bars(&device) && device.slot.held && words[0] == 0x3d160004 && count == 4);
    nec();
    masks[0] = 0xfffd0004;
    assert(!pci_bars(&device) && !device.slot.held);
    nec();
    words[0] |= 0x1000;
    assert(!pci_bars(&device) && !device.slot.held);
    reset();
    words[5] = 4;
    assert(!pci_bars(&device) && count == 10);
    reset();
    words[0] = 0xcf9;
    masks[0] = 0xfff9;
    assert(!pci_bars(&device) && device.command == PCI_NO_INTX);
    puts("Phase 9 BAR sizing, restoration and isolation tests passed");
    return 0;
}
