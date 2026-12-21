/* SPDX-License-Identifier: MIT */
#include "device_pci.h"
#include "../../abi/include/pacha/invoke.h"
#if __has_include(<errno.h>)
#include <errno.h>
#else
#include <bits/errno.h>
#endif

#define PH_PCI_PAGE_SIZE 4096ul

static int native_status(int result)
{
    switch (result) {
    case 0: return 0;
    case PACHA_INVALID: return -EINVAL;
    case PACHA_NO_MEMORY: return -ENOMEM;
    case PACHA_BUSY: return -EBUSY;
    case PACHA_DENIED: return -EACCES;
    case PACHA_BAD_FD: return -ENODEV;
    case PACHA_QUOTA: return -ENOSPC;
    default: return -EIO;
    }
}

static int config_range(uint32_t offset, uint32_t width) {
    return (width == 1 || width == 2 || width == 4) &&
        offset < 4096 && width <= 4096 - offset && offset % width == 0;
}

static int config_read_raw(struct ph_pci *pci, uint32_t offset, uint32_t width,
    uint32_t *out) {
    if (!pci->admitted) return -ENODEV;
    if (!out || !config_range(offset, width)) return -EINVAL;
    struct pacha_access query = {.space = PACHA_PCI_CONFIG, .offset = offset, .width = width};
    uint64_t value;
    int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, pci->config.device_fd,
                          &query, sizeof query, &value, sizeof value);
    if (!rc) *out = value;
    return native_status(rc);
}

static bool bar_access(uint32_t offset) {
    return offset >= 0x10 && offset < 0x28;
}

static uint32_t access_mask(uint32_t width) {
    return width == 4 ? UINT32_MAX : (UINT32_C(1) << (width * 8)) - 1;
}

static int config_read(void *context, uint32_t offset, uint32_t width, uint32_t *out) {
    struct ph_pci *pci = context;
    if (!pci->admitted) return -ENODEV;
    if (!out || !config_range(offset, width)) return -EINVAL;
    if (bar_access(offset)) {
        unsigned i = (offset - 0x10) / 4;
        uint32_t word = (pci->sizing_bars & (1u << i)) ? pci->bar_mask[i] : pci->bar_value[i];
        *out = (word >> ((offset & 3) * 8)) & access_mask(width);
        return 0;
    }
    int result = config_read_raw(pci, offset, width, out);
    if (result) return result;
    if (offset == 4) {
        /* 実機のバスマスタと割込みはDMA・IRQの寿命に従う。Linuxには要求値を返す。 */
        *out = (*out & ~0xffffu) | (pci->command & access_mask(width));
    } else if (offset == 5) {
        *out = pci->command >> 8;
    }
    return 0;
}

static int config_write(void *context, uint32_t offset, uint32_t width, uint32_t value) {
    struct ph_pci *pci = context;

    if (!pci->admitted) return -ENODEV;
    if (!config_range(offset, width)) return -EINVAL;
    /* Linuxのサイズ照会で実機のBARを変更すると、ほかの装置と衝突し得る。 */
    if (bar_access(offset)) {
        unsigned i = (offset - 0x10) / 4;
        if (pci->hidden_io_bars & (1u << i)) return 0;
        unsigned shift = (offset & 3) * 8;
        if (width == 4 && value == UINT32_MAX) {
            pci->sizing_bars |= 1u << i;
            return 0;
        }
        if ((value & access_mask(width)) != ((pci->bar_value[i] >> shift) & access_mask(width)))
            return -EACCES;
        pci->sizing_bars &= ~(1u << i);
        return 0;
    }
    if (offset == 4 || offset == 5) {
        unsigned shift = (offset - 4) * 8;
        uint32_t mask = access_mask(width) << shift;
        uint16_t next = (pci->command & ~mask) | ((value << shift) & mask);
        if (pci->hidden_io_bars && !pci->legacy_vga_io) next &= ~1u;
        if ((next ^ pci->command) & ~0x407u) return -EACCES;
        pci->command = next;
        return 0;
    }
    uint32_t current;
    int rc = config_read_raw(pci, offset, width, &current);
    if (rc) return rc;
    return current == (value & access_mask(width)) ? 0 : -EACCES;
}

/* 予約領域とMMIOの交換を1回のmemory.mapで行う。別の割当てが入れる穴を作らない。 */
static int replace_window(const struct ph_pci *pci, uintptr_t address, size_t length,
                          int source, uint32_t prot)
{
    struct pacha_mapping region = {
        .address = address, .bytes = length, .source = source, .placement = PACHA_REPLACE,
        .private_copy = source == PACHA_NO_FD, .protection = prot, .ceiling = prot,
    };
    struct pacha_list list = {(uintptr_t)&region, 1};
    uint64_t placed;
    int result = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, pci->config.task_fd,
                              &list, sizeof list, &placed, sizeof placed);
    return native_status(result);
}

static int memory_map(void *context, void *address, uint64_t physical,
    size_t length, unsigned int protection, enum kobox_mmio_cache cache) {
    if (cache != KOBOX_MMIO_UC && cache != KOBOX_MMIO_UC_MINUS)
        return -EOPNOTSUPP;
    struct ph_pci *pci = context;
    const struct ph_pci_config *config = &pci->config;
    const uintptr_t target = (uintptr_t)address;
    const uintptr_t base = (uintptr_t)config->reservation;
    struct ph_pci_mapping *slot = NULL;

    if (!pci->admitted) return -ENODEV;
    /* x86 MMIO cannot implement write-only access. Do not silently add READ. */
    if (!target || !length || (target | physical | length) % PH_PCI_PAGE_SIZE ||
        target > UINTPTR_MAX - length || physical > UINT64_MAX - length ||
        !(protection & KOBOX_LINUX_MEMORY_READ) ||
        protection & ~(KOBOX_LINUX_MEMORY_READ | KOBOX_LINUX_MEMORY_WRITE)) return -EINVAL;
    if (target < base || target - base >= config->reservation_size ||
        length > config->reservation_size - (target - base)) return -ERANGE;

    for (size_t i = 0; i < config->mapping_capacity; ++i) {
        struct ph_pci_mapping *mapping = &config->mappings[i];
        if (!mapping->length) {
            if (!slot) slot = mapping;
        } else if (target < mapping->address + mapping->length &&
            mapping->address < target + length) {
            return -EBUSY;
        }
    }
    if (!slot) return -ENOSPC;

    for (unsigned int bar = 0; bar < KOBOX_PCI_MEMORY_WINDOWS; ++bar) {
        const struct ph_bar *info = &pci->bars[bar];
        if (!info->size) continue;
        const uint64_t first_page = info->start & ~(uint64_t)(PH_PCI_PAGE_SIZE - 1);
        const uint64_t end_page = (info->end + PH_PCI_PAGE_SIZE) &
            ~(uint64_t)(PH_PCI_PAGE_SIZE - 1);
        if (physical < first_page || physical >= end_page ||
            length > end_page - physical) continue;

        int write = protection & KOBOX_LINUX_MEMORY_WRITE;
        struct pacha_mmio mmio = {
            .create = {PACHA_NO_FD, 0, PACHA_R_READ | (write ? PACHA_R_WRITE : 0)},
            .range = {physical, length}, .attributes = PACHA_UC,
        };
        int view = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MMIO, config->device_fd,
                                &mmio, sizeof mmio, NULL, 0);
        if (view < 0) return native_status(view);
        int rc = replace_window(pci, target, length, view, PACHA_VM_READ | (write ? PACHA_VM_WRITE : 0));
        /* 成功後は写像が参照を保持する。失敗時にも一時FDは残さない。 */
        if (pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, view, NULL, 0, NULL, 0))
            __builtin_trap();
        if (rc) return rc;
        *slot = (struct ph_pci_mapping){.address = target, .length = length};
        return 0;
    }
    return -ERANGE;
}

static int memory_unmap(void *context, void *address, size_t length) {
    struct ph_pci *pci = context;

    for (size_t i = 0; i < pci->config.mapping_capacity; ++i) {
        struct ph_pci_mapping *mapping = &pci->config.mappings[i];
        if (!length || mapping->address != (uintptr_t)address || mapping->length != length)
            continue;
        int result = replace_window(pci, mapping->address, length, PACHA_NO_FD, 0);
        if (result) return result;
        *mapping = (struct ph_pci_mapping){0};
        return 0;
    }
    return -ENOENT;
}

static int discover_bars(struct ph_pci *pci) {
    uint32_t header;
    int result = config_read_raw(pci, 0x0e, 1, &header);
    if (result) return result;
    if (header & 0x7f) return -EOPNOTSUPP; /* Endpoint, not a PCI bridge. */
    uint32_t class_revision, command;
    result = config_read_raw(pci, 8, 4, &class_revision);
    if (result) return result;
    result = config_read_raw(pci, 4, 2, &command);
    if (result) return result;
    pci->command = command;
    pci->legacy_vga_io = !pci->config.segment && !pci->config.bus &&
        (class_revision >> 8) == 0x030000 && (command & 1u);

    for (unsigned int bar = 0; bar < KOBOX_PCI_MEMORY_WINDOWS; ++bar) {
        struct ph_bar *info = &pci->bars[bar];
        uint32_t raw;
        result = config_read_raw(pci, 0x10 + bar * 4, 4, &raw);
        if (result) return result;
        if (!raw) continue;
        if (raw & 1) {
            pci->hidden_io_bars |= 1u << bar;
            continue;
        }
        if (((raw >> 1) & 3) == 1 || ((raw >> 1) & 3) == 3)
            return -EOPNOTSUPP; /* No obsolete MMIO BAR emulation. */
        struct pacha_resource resource;
        uint64_t index = bar;
        int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, pci->config.device_fd,
                              &index, sizeof index, &resource, sizeof resource);
        if (rc) return native_status(rc);
        if (resource.kind != PACHA_MMIO_BAR || !resource.bytes || !resource.start ||
            resource.start > UINT64_MAX - resource.bytes ||
            resource.start + resource.bytes > UINT64_MAX - PH_PCI_PAGE_SIZE + 1 ||
            (resource.start & 0xfffffff0u) != (raw & 0xfffffff0u)) return -EPROTO;
        *info = (struct ph_bar){resource.start, resource.bytes, resource.start + resource.bytes - 1};
        for (unsigned int prior = 0; prior < bar; ++prior) {
            const struct ph_bar *other = &pci->bars[prior];
            if (other->size && other->start <= info->end && info->start <= other->end)
                return -EPROTO;
        }
        uint64_t mask = ~(info->size - 1);
        pci->bar_value[bar] = raw;
        pci->bar_mask[bar] = ((uint32_t)mask & ~15u) | (raw & 15u);
        pci->host.windows[pci->host.window_count++] =
            (struct kobox_linux_pci_window){.start = info->start, .length = info->size};
        if (raw & 4) {
            if (++bar == KOBOX_PCI_MEMORY_WINDOWS) return -EPROTO;
            pci->bar_value[bar] = info->start >> 32;
            pci->bar_mask[bar] = mask >> 32;
        }
    }
    if (!pci->host.window_count)
        return pci->hidden_io_bars ? -EOPNOTSUPP : -ENODEV;
    if (pci->hidden_io_bars && !pci->legacy_vga_io) pci->command &= ~1u;
    return 0;
}

long ph_pci_port_io(void *context, uint16_t port, bool writing, uint8_t value)
{
    struct ph_pci *pci = context;
    if (!pci || !pci->admitted || !pci->legacy_vga_io) return -ENODEV;
    struct pacha_access op = {
        .space = PACHA_PORT_IO, .offset = port, .width = 1, .write = writing, .value = value,
    };
    uint64_t result = 0;
    int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, pci->config.device_fd,
                          &op, sizeof op, &result, sizeof result);
    return rc ? native_status(rc) : (long)result;
}

int ph_pci_init(struct ph_pci *pci, const struct ph_pci_config *config)
{
    if (!pci || !config || pci->config.generation || !config->generation ||
        config->device_fd < 0 || config->task_fd < 0 ||
        config->segment > UINT16_MAX || config->bus > UINT8_MAX || config->devfn > UINT8_MAX ||
        !config->reservation || !config->reservation_size ||
        ((uintptr_t)config->reservation | config->reservation_size) % PH_PCI_PAGE_SIZE ||
        (uintptr_t)config->reservation > UINTPTR_MAX - config->reservation_size ||
        !config->mappings || !config->mapping_capacity ||
        config->mapping_capacity > SIZE_MAX / sizeof(*config->mappings))
        return -EINVAL;
    uint64_t index = PACHA_IRQ_INFO;
    struct pacha_resource resource;
    int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, config->device_fd,
                          &index, sizeof index, &resource, sizeof resource);
    if (rc) return native_status(rc);
    if (resource.kind != PACHA_INTERRUPTS) return -ENODEV;
    struct ph_pci candidate = {
        .config = *config, .native_device = resource.id, .admitted = 1,
        .host = {.size = sizeof(candidate.host), .segment = config->segment,
            .bus = config->bus, .devfn = config->devfn,
            .config_read = config_read, .config_write = config_write,
            .memory_map = memory_map, .memory_unmap = memory_unmap},
    };
    int result = discover_bars(&candidate);
    if (result) return result;
    __builtin_memset(config->mappings, 0, config->mapping_capacity * sizeof(*config->mappings));
    *pci = candidate;
    pci->host.context = pci;
    return 0;
}

int ph_pci_revoke(struct ph_pci *pci, uint64_t generation) {
    if (!pci || !generation || pci->config.generation != generation) return -ESTALE;
    pci->admitted = 0;
    return 0;
}

int ph_pci_destroy(struct ph_pci *pci) {
    if (!pci || !pci->config.generation) return -EINVAL;
    if (pci->admitted) return -EBUSY;
    for (size_t i = 0; i < pci->config.mapping_capacity; ++i)
        if (pci->config.mappings[i].length) return -EBUSY;
    *pci = (struct ph_pci){0};
    return 0;
}
