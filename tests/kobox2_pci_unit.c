/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../abi/include/pacha/invoke.h"

#ifndef BAR_BASE
#define BAR_BASE UINT64_C(0x120000000)
#endif
#define BASE UINT64_C(0x200000000)
static uint32_t config[1024];
static int mapped, views, fail_map, deny;
static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *in,
                        uint64_t bytes, void *out, uint64_t capacity)
{
    if (group == PACHA_SYS_FD) {
        assert(op == PACHA_FD_CLOSE && fd == 7 && views == 1);
        --views;
        return 0;
    }
    if (group == PACHA_SYS_MEMORY) {
        const struct pacha_list *list = in;
        assert(op == PACHA_MEMORY_MAP && fd == 3 && list->count == 1);
        const struct pacha_mapping *m = (void *)list->address;
        assert(m->placement == PACHA_REPLACE && m->address == BASE && m->bytes == 4096);
        if (fail_map) return PACHA_NO_MEMORY;
        if (m->source == PACHA_NO_FD) {
            assert(mapped && !m->ceiling && !m->protection && m->private_copy);
            mapped = 0;
        } else {
            assert(!mapped && m->source == 7 && m->protection == 3 && m->ceiling == 3);
            mapped = 1;
        }
        *(uint64_t *)out = BASE;
        return 0;
    }
    assert(group == PACHA_SYS_DEVICE && fd == 0);
    if (deny) return PACHA_DENIED;
    if (op == PACHA_DEVICE_ACCESS) {
        const struct pacha_access *a = in;
        assert(bytes == sizeof *a && capacity == 8);
        if (a->space == PACHA_PORT_IO) {
            assert(a->offset == 0x3cc && a->width == 1);
            *(uint64_t *)out = a->write ? 0 : 0xa5;
        } else {
            assert(!a->write && a->offset + a->width <= sizeof config);
            *(uint64_t *)out = 0;
            memcpy(out, (unsigned char *)config + a->offset, a->width);
        }
        return 0;
    }
    if (op == PACHA_DEVICE_INSPECT) {
        uint64_t index = *(const uint64_t *)in;
        assert(index == PACHA_IRQ_INFO || index == 0);
        *(struct pacha_resource *)out = (struct pacha_resource){
            .kind = index ? PACHA_INTERRUPTS : PACHA_MMIO_BAR, .id = 42,
            .start = BAR_BASE, .bytes = 0x4000,
        };
        return 0;
    }
    assert(op == PACHA_DEVICE_MMIO);
    const struct pacha_mmio *m = in;
    assert(m->range.address == BAR_BASE + 4096 && m->range.bytes == 4096);
    assert(m->attributes == PACHA_UC && m->create.rights == (PACHA_R_READ | PACHA_R_WRITE));
    ++views;
    return 7;
}

#define pacha_invoke dispatch
#include "../userland/kobox2_adapter/device_pci.c"

int main(void)
{
    struct ph_pci pci = {0};
    struct ph_pci_mapping slot;
    struct ph_pci_config cfg = {
        .device_fd = 0, .task_fd = 3, .generation = 7,
        .reservation = (void *)BASE, .reservation_size = 0x10000,
        .mappings = &slot, .mapping_capacity = 1,
    };
    config[0] = 0x10501af4;
    config[4] = (uint32_t)BAR_BASE | 4;
    config[5] = BAR_BASE >> 32;
    config[6] = 0x5001;
    deny = 1;
    assert(ph_pci_init(&pci, &cfg) == -EACCES);
    deny = 0;
    assert(!ph_pci_init(&pci, &cfg));
    const struct kobox_linux_pci_host *h = &pci.host;
    assert(h->window_count == 1 && h->windows[0].start == BAR_BASE && pci.native_device == 42);
    uint32_t v;
    assert(!h->config_read(&pci, 1, 1, &v) && v == 0x1a);
    assert(h->config_read(&pci, 1, 2, &v) == -EINVAL);
    assert(!h->config_write(&pci, 4, 2, 7));
    assert(!h->config_read(&pci, 4, 2, &v) && v == 6 && !config[1]);
    assert(!h->config_write(&pci, 0x10, 4, UINT32_MAX));
    assert(!h->config_read(&pci, 0x10, 4, &v) && v == 0xffffc004);
    assert(h->config_write(&pci, 0x10, 4, 0x1000) == -EACCES);
    assert(!h->config_write(&pci, 0x10, 4, config[4]));
    assert(!h->config_read(&pci, 0x14, 4, &v) && v == BAR_BASE >> 32);
    assert(!h->config_read(&pci, 0x18, 4, &v) && !v);
    void *target = cfg.reservation;
    assert(h->memory_map(&pci, target, BAR_BASE, 4096, 2, KOBOX_MMIO_UC) == -EINVAL);
    assert(h->memory_map(&pci, target, BAR_BASE + 0x4000, 4096, 3, KOBOX_MMIO_UC) == -ERANGE);
    assert(h->memory_map(&pci, target, BAR_BASE, 4096, 3, KOBOX_MMIO_WB) == -EOPNOTSUPP);
    fail_map = 1;
    assert(h->memory_map(&pci, target, BAR_BASE + 4096, 4096, 3, KOBOX_MMIO_UC) == -ENOMEM);
    assert(!mapped && !views && !slot.length);
    fail_map = 0;
    assert(!h->memory_map(&pci, target, BAR_BASE + 4096, 4096, 3, KOBOX_MMIO_UC_MINUS));
    assert(mapped && !views && slot.length);
    assert(h->memory_map(&pci, target, BAR_BASE, 4096, 3, KOBOX_MMIO_UC) == -EBUSY);
    assert(ph_pci_revoke(&pci, 6) == -ESTALE);
    assert(!ph_pci_revoke(&pci, 7));
    assert(h->config_read(&pci, 0, 4, &v) == -ENODEV);
    assert(ph_pci_destroy(&pci) == -EBUSY);
    fail_map = 1;
    assert(h->memory_unmap(&pci, target, 4096) == -ENOMEM && mapped && slot.length);
    fail_map = 0;
    assert(!h->memory_unmap(&pci, target, 4096) && !mapped);
    assert(!ph_pci_destroy(&pci));
    config[1] = 1;
    config[2] = 0x03000000;
    assert(!ph_pci_init(&pci, &cfg) && pci.legacy_vga_io);
    assert(ph_pci_port_io(&pci, 0x3cc, false, 0) == 0xa5);
    assert(!ph_pci_revoke(&pci, 7) && !ph_pci_destroy(&pci));
    config[4] = config[5] = 0;
    assert(ph_pci_init(&pci, &cfg) == -EOPNOTSUPP);
    config[6] = 0;
    assert(ph_pci_init(&pci, &cfg) == -ENODEV);
    puts("PASS native PCI, BAR probes, MMIO replacement and revocation");
}
