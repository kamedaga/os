/* SPDX-License-Identifier: MIT */
#include "link_namespace.h"
#include "../../gpud/discovery.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Use the same filed publication and reverse-order removal as DRM. */
static struct gpud_discovery graph;

static void entry(enum gpud_discovery_kind kind, const char *parent,
    const char *name, const char *value)
{
    struct gpud_discovery_entry *e = &graph.entries[graph.count++];
    e->kind = kind;
    snprintf(e->path, sizeof(e->path), "%s/%s", parent, name);
    if (value) snprintf(e->value, sizeof(e->value), "%s", value);
}

void netd_link_namespace_remove(pacha_fd_t filed)
{
    if (graph.published) (void)gpud_discovery_remove(&graph, filed);
}

int netd_link_namespace_publish(pacha_fd_t filed, uint64_t pci,
    const struct netd_link_info *link, int wireless)
{
    if (!link || link->interface_id != NETD_LINK_ID_PRIMARY ||
        (pci >> 32) != 0x50434900 || (pci & UINT64_C(0xff00e0f8))) return -EINVAL;
    netd_link_namespace_remove(filed);
    if (graph.published) return -EBUSY;
    memset(&graph, 0, sizeof(graph));
    const unsigned bus = (unsigned)(pci >> 16) & 255;
    char busdir[48], pcidir[80], netdir[96], iface[112], value[144];
    snprintf(busdir, sizeof(busdir), "/sys/devices/pci0000:%02x", bus);
    snprintf(pcidir, sizeof(pcidir), "%s/0000:%02x:%02x.%u", busdir, bus,
        (unsigned)(pci >> 8) & 31, (unsigned)pci & 7);
    snprintf(netdir, sizeof(netdir), "%s/net", pcidir);
    snprintf(iface, sizeof(iface), "%s/net0", netdir);
    const char *parents[] = {"/sys", "/sys/devices", "/sys/class", "/sys/class/net",
        "/run", "/run/udev", "/run/udev/data", busdir, pcidir, netdir};
    for (size_t i = 0; i < sizeof(parents) / sizeof(parents[0]); ++i)
        entry(GPUD_DISC_DIR, "", parents[i] + 1, NULL);
    graph.ancestor_count = graph.count;
    entry(GPUD_DISC_DIR, netdir, "net0", NULL);
    entry(GPUD_DISC_LINK, iface, "device", "../..");
    entry(GPUD_DISC_LINK, iface, "subsystem", "../../../../../class/net");
    snprintf(value, sizeof(value), "%u\n", link->interface_id);
    entry(GPUD_DISC_TEXT, iface, "ifindex", value);
    entry(GPUD_DISC_TEXT, iface, "type", "1\n"); /* Ethernet framing on both NICs. */
    snprintf(value, sizeof(value), "%02x:%02x:%02x:%02x:%02x:%02x\n",
        link->mac[0], link->mac[1], link->mac[2], link->mac[3], link->mac[4], link->mac[5]);
    entry(GPUD_DISC_TEXT, iface, "address", value);
    snprintf(value, sizeof(value), "%u\n", link->mtu);
    entry(GPUD_DISC_TEXT, iface, "mtu", value);
    snprintf(value, sizeof(value), "INTERFACE=net0\nIFINDEX=%u\n%s",
        link->interface_id, wireless ? "DEVTYPE=wlan\n" : "");
    entry(GPUD_DISC_TEXT, iface, "uevent", value);

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return -EIO;
    snprintf(value, sizeof(value), "I:%llu\n",
        (unsigned long long)now.tv_sec * 1000000 + now.tv_nsec / 1000);
    char key[20];
    snprintf(key, sizeof(key), "n%u", link->interface_id);
    entry(GPUD_DISC_TEXT, "/run/udev/data", key, value);
    snprintf(value, sizeof(value), "../../%s", iface + strlen("/sys/"));
    entry(GPUD_DISC_LINK, "/sys/class/net", "net0", value);
    int error = gpud_discovery_publish(&graph, filed);
    /* Other services may populate the common sysfs and udev directories. */
    graph.owned &= ~((UINT64_C(1) << graph.ancestor_count) - 1);
    if (!graph.owned) graph.published = 0;
    return error;
}
