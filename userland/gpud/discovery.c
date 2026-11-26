/* SPDX-License-Identifier: MIT */
#include "discovery.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static void add(struct gpud_discovery *d, enum gpud_discovery_kind kind,
    const char *path, const char *value, uint64_t dev)
{
    struct gpud_discovery_entry *e = &d->entries[d->count++];
    e->kind = kind;
    snprintf(e->path, sizeof(e->path), "%s", path);
    snprintf(e->value, sizeof(e->value), "%s", value ? value : "");
    e->dev = dev;
}

static void add_drm_node(struct gpud_discovery *d, const char *pci,
    const char *name, unsigned minor)
{
    char base[112], path[160], value[160];
    snprintf(base, sizeof(base), "%s/drm/%s", pci, name);
    add(d, GPUD_DISC_DIR, base, NULL, 0);
    snprintf(path, sizeof(path), "%s/device", base);
    add(d, GPUD_DISC_LINK, path, "../..", 0);
    snprintf(path, sizeof(path), "%s/subsystem", base);
    add(d, GPUD_DISC_LINK, path, "../../../../../class/drm", 0);
    snprintf(path, sizeof(path), "%s/dev", base);
    snprintf(value, sizeof(value), "226:%u\n", minor);
    add(d, GPUD_DISC_TEXT, path, value, 0);
    snprintf(path, sizeof(path), "%s/uevent", base);
    snprintf(value, sizeof(value), "MAJOR=226\nMINOR=%u\nDEVNAME=dri/%s\n", minor, name);
    add(d, GPUD_DISC_TEXT, path, value, 0);
    snprintf(path, sizeof(path), "/sys/dev/char/226:%u", minor);
    snprintf(value, sizeof(value), "../../%s", base + strlen("/sys/"));
    add(d, GPUD_DISC_LINK, path, value, 0);
    snprintf(path, sizeof(path), "/sys/class/drm/%s", name);
    add(d, GPUD_DISC_LINK, path, value, 0);
    /* Make the node visible only after its complete discovery graph exists. */
    snprintf(path, sizeof(path), "/dev/dri/%s", name);
    add(d, GPUD_DISC_NODE, path, NULL, (226u << 8) | minor);
}

int gpud_discovery_prepare(struct gpud_discovery *d, pacha_fd_t device_fd, int primary)
{
    struct pacha_capsule_info cap = {0};
    uint32_t id, sub, class_revision, header;
    if (!d) return -EINVAL;
    memset(d, 0, sizeof(*d));
    int err = pacha_capsule_query(device_fd, &cap);
    if (err) return err;
    /* The native PCI resource ID encodes bus/device/function. Reject other
     * resource kinds rather than manufacturing a PCI address for libdrm. */
    if (cap.kind != PACHA_CAPSULE_KIND_DEVICE ||
        (cap.device & UINT64_C(0xffffffff00000000)) != UINT64_C(0x5043490000000000) ||
        (cap.device & UINT64_C(0xff00e0f8))) return -ENODEV;
    if ((err = pacha_capsule_pci_config_read(device_fd, 0, 4, &id)) ||
        (err = pacha_capsule_pci_config_read(device_fd, 8, 4, &class_revision)) ||
        (err = pacha_capsule_pci_config_read(device_fd, 14, 1, &header)) ||
        (err = pacha_capsule_pci_config_read(device_fd, 44, 4, &sub))) return err;
    if ((id & 0xffffu) == 0xffffu || (header & 0x7f)) return -ENODEV;
    /* Both standard indexes exist even when this publisher provides only
     * character devices; an absent block index aborts libudev enumeration. */
    const char *parents[] = {"/sys", "/sys/dev", "/sys/dev/char", "/sys/dev/block",
        "/sys/bus", "/sys/bus/pci", "/sys/class", "/sys/class/drm", "/dev/dri",
        "/sys/bus/pci/devices", "/sys/devices"};
    d->ancestor_count = sizeof(parents)/sizeof(*parents);
    for (size_t i = 0; i < d->ancestor_count; ++i)
        add(d, GPUD_DISC_DIR, parents[i], NULL, 0);
    char bus[32], bdf[32], pci[80];
    char path[160], value[160];
    snprintf(bus, sizeof(bus), "/sys/devices/pci0000:%02x", (unsigned)(cap.device >> 16) & 255);
    snprintf(bdf, sizeof(bdf), "0000:%02x:%02x.%u", (unsigned)(cap.device >> 16) & 255,
        (unsigned)(cap.device >> 8) & 31, (unsigned)cap.device & 7);
    add(d, GPUD_DISC_DIR, bus, NULL, 0);
    ++d->ancestor_count;
    snprintf(pci, sizeof(pci), "%s/%s", bus, bdf);
    /* libudev accepts device syspaths under /sys/devices and derives parent
     * subsystems from this graph. /sys/dev/char and /sys/class are indexes,
     * not device directories: putting metadata there made libdrm work while
     * standard libudev (and KWin) silently rejected every GPU. Keep both
     * indexes pointing at the same capability-derived PCI/device identity.
     * Use Linux's relative symlinks: libudev resolves sysfs links itself. */
    add(d, GPUD_DISC_DIR, pci, NULL, 0);
    snprintf(path, sizeof(path), "%s/subsystem", pci);
    add(d, GPUD_DISC_LINK, path, "../../../bus/pci", 0);
    snprintf(path, sizeof(path), "%s/uevent", pci);
    snprintf(value, sizeof(value), "PCI_SLOT_NAME=0000:%02x:%02x.%u\nPCI_ID=%04X:%04X\n",
        (unsigned)(cap.device >> 16) & 255, (unsigned)(cap.device >> 8) & 31,
        (unsigned)cap.device & 7, id & 65535, id >> 16);
    add(d, GPUD_DISC_TEXT, path, value, 0);
    const char *names[] = {"vendor", "device", "subsystem_vendor", "subsystem_device", "revision", "class"};
    const uint32_t values[] = {id & 65535, id >> 16, sub & 65535, sub >> 16, class_revision & 255u, class_revision >> 8};
    for (size_t i = 0; i < sizeof(names)/sizeof(*names); ++i) {
        snprintf(path, sizeof(path), "%s/%s", pci, names[i]);
        snprintf(value, sizeof(value), i == 5 ? "0x%06x\n" : "0x%04x\n", values[i]);
        add(d, GPUD_DISC_TEXT, path, value, 0);
    }
    /* libpci enumerates this index before EGL/GLX probing. Publish only the
     * PCI function granted to this gpud, with class read from its capability. */
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s", bdf);
    snprintf(value, sizeof(value), "../../../%s", pci + strlen("/sys/"));
    add(d, GPUD_DISC_LINK, path, value, 0);
    snprintf(path, sizeof(path), "%s/drm", pci);
    add(d, GPUD_DISC_DIR, path, NULL, 0);
    add_drm_node(d, pci, "renderD128", 128);
    if (primary) add_drm_node(d, pci, "card0", 0);
    return 0;
}
