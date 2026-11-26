/* SPDX-License-Identifier: MIT */
#ifndef PACHA_POWERD_BOOT_CONFIG_H
#define PACHA_POWERD_BOOT_CONFIG_H
#include <stdint.h>
/* Tiger Lake-LP exposes up to four supported LPSS I2C controller IDs.
 * The firmware evaluator selects a candidate by its resolved PCI address. */
enum { POWERD_I2C_CANDIDATES = 4 };
struct powerd_i2c_candidate {
    uint32_t fd, segment, bus, devfn;
};
struct powerd_boot_config {
    uint64_t size, device_fd, filed_fd, tables_fd, tables_bytes, pci_fd, pci_bytes, log_fd, netd_fd, input_source_fd, gpio_fd, gpio_irq, display_ready_fd;
    struct powerd_i2c_candidate i2c[POWERD_I2C_CANDIDATES];
};
#endif
