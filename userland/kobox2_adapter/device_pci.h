/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_DEVICE_PCI_H
#define PACHA_KOBOX_DEVICE_PCI_H

#include <stdbool.h>
#include "boot/pci_host.h"


struct ph_pci_mapping {
    uintptr_t address;
    size_t length;
};

struct ph_pci_config {
    int32_t device_fd, task_fd;
    uint64_t generation;
    /* Local Linux topology, not a hardware address or additional authority.
     * Every config transaction still addresses only device_fd. */
    uint32_t segment, bus, devfn;
    void *reservation;
    size_t reservation_size;
    struct ph_pci_mapping *mappings;
    size_t mapping_capacity;
};

struct ph_bar { uint64_t start, size, end; };

struct ph_pci {
    struct kobox_linux_pci_host host;
    struct ph_pci_config config;
    struct ph_bar bars[KOBOX_PCI_MEMORY_WINDOWS];
    uint64_t native_device;
    /* Linux probes BAR sizes by writing all ones. Keep those probe latches
     * local: the native address belongs to the resource capability. */
    uint32_t bar_value[KOBOX_PCI_MEMORY_WINDOWS];
    uint32_t bar_mask[KOBOX_PCI_MEMORY_WINDOWS];
    uint16_t command;
    uint8_t sizing_bars;
    uint8_t hidden_io_bars;
    bool legacy_vga_io;
    unsigned int admitted;
};

/* 装置とTaskのFD、予約領域、記録配列は呼出元が保持する。
 * revoke後は新しい写像を禁止し、既存の写像をすべて撤去してからdestroyする。 */
int ph_pci_init(struct ph_pci *pci, const struct ph_pci_config *config);
int ph_pci_revoke(struct ph_pci *pci, uint64_t generation);
int ph_pci_destroy(struct ph_pci *pci);
long ph_pci_port_io(void *context, uint16_t port, bool writing, uint8_t value);
/* Consume private PFNs, validate one authorized BAR, then replace them with
 * BAR-relative offsets. No physical address is exposed to the client. */
long ph_pci_export_pages(struct ph_pci *pci, uint64_t *pages, size_t count,
                        unsigned int protection, enum kobox_mmio_cache cache);

#endif
