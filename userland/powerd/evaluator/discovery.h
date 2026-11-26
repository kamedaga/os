/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef POWERD_DISCOVERY_H
#define POWERD_DISCOVERY_H
#include <stdint.h>
#include <stddef.h>

struct power_extent { uint64_t address, bytes; int writable; };
/* One platform resource window per Intel pinctrl community, in _CRS order.
 * Tiger Lake-LP and Tiger Lake-H expose at most five communities. */
#define POWER_GPIO_WINDOWS 5
struct power_gpio_resources {
    struct power_extent windows[POWER_GPIO_WINDOWS];
    uint32_t count, gsi;
    uint8_t level, low, shared, have_irq, irq_audited;
};
struct power_video_byte { uint64_t address; uint8_t value; };
struct power_video_state { struct power_video_byte *bytes; size_t count; };
struct power_discovery {
    struct power_video_state *video_state;
    void *context;
    void (*diagnostic)(void *, const char *);
    /* Reads must be backed by a verified ACPI NVS range on the running
     * machine. The region is the AML operand evaluated by ACPICA. */
    int (*read_nvs)(void *, struct power_extent region, uint64_t address,
                    unsigned bits, uint64_t *value);
    int (*read_mmio)(void *, struct power_extent region, struct power_extent reservation,
                     uint64_t address, unsigned bits, uint64_t *value);
    int (*read_pci)(void *, unsigned segment, unsigned bus, unsigned device,
                    unsigned function, unsigned offset, unsigned bits, uint64_t *value);
    void (*i2c_hid)(void *, unsigned segment, unsigned bus, unsigned devfn);
    void (*gpio)(void *, const struct power_gpio_resources *);
    void (*pci_intx)(void *, unsigned segment, unsigned bus, unsigned devfn,
                     unsigned pin, uint32_t gsi);
    void (*root_window)(void *, unsigned segment, unsigned bus, unsigned devfn,
                        struct power_extent window);
    int (*absent_pci_id)(void *, uint64_t address, unsigned bits);
    int (*permit_store)(void *, struct power_extent, uint64_t address, uint8_t mask, uint8_t value,
                        int private_only);
    int (*found)(void *, struct power_extent, struct power_extent reservation);
};
int power_discover(const void *snapshot, size_t bytes, const struct power_discovery *ops);
#endif
