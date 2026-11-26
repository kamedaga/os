/* SPDX-License-Identifier: MIT */
#ifndef PACHA_ACPI_PCI_H
#define PACHA_ACPI_PCI_H
#include <stdint.h>
#include <stddef.h>

/* One record per enumerated PCI function, including functions whose device
 * capability is retained by another owner. Only captured bytes may be read. */
struct pacha_acpi_pci_record {
    uint16_t bdf, length;
    uint8_t config[256];
};

static inline int pacha_acpi_pci_read(const struct pacha_acpi_pci_record *records, size_t count,
    unsigned segment, unsigned bus, unsigned device, unsigned function,
    unsigned offset, unsigned bits, uint64_t *value)
{
    if (!records || !count || !value || segment || bus > 255 || device > 31 || function > 7 ||
        (bits != 8 && bits != 16 && bits != 32 && bits != 64) || offset > 4096 - bits / 8)
        return -1;
    unsigned bdf = (bus << 8) | (device << 3) | function;
    for (size_t i = 0; i < count; ++i) {
        const struct pacha_acpi_pci_record *r = &records[i];
        if (r->bdf != bdf) continue;
        if (r->length > sizeof(r->config) || offset + bits / 8 > r->length) return -1;
        *value = 0;
        for (unsigned j = 0; j < bits / 8; ++j) *value |= (uint64_t)r->config[offset+j] << (j*8);
        return 0;
    }
    *value = UINT64_MAX >> (64 - bits);
    return 0;
}
#endif
