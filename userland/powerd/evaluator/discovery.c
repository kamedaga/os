/* SPDX-License-Identifier: GPL-2.0-only */
#include "discovery.h"
#include "power_tables.h"
#include <acpi/acpi.h>
#include "accommon.h"
#include "power_ecam.h"
#include "acdispat.h"
#include "acnamesp.h"
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* Synthetic addresses refer only to the pinned table image, never process
 * pointers. SystemMemory AML is handled separately, through read_nvs. */
static const u64 table_base = 0x1000;
static const struct power_discovery *active_ops;
static struct region_list {
    struct power_extent *data;
    size_t count;
} *hid_gpio_windows;
void power_namespace_log(const char *text)
{
    if (active_ops && active_ops->diagnostic)
        active_ops->diagnostic(active_ops->context, text);
}
acpi_status acpi_os_read_pci_configuration(struct acpi_pci_id *id, u32 reg, u64 *out, u32 width)
{
    if (!active_ops || !active_ops->read_pci || !id || !out ||
        (width != 8 && width != 16 && width != 32 && width != 64) ||
        reg > 4096 - width / 8) return AE_ACCESS;
    uint64_t value;
    if (active_ops->read_pci(active_ops->context, id->segment, id->bus, id->device,
                             id->function, reg, width, &value)) return AE_ACCESS;
    *out = value;
    return AE_OK;
}
static struct acpi_table_mcfg *mcfg;
static void *image;
static size_t image_bytes;
acpi_physical_address acpi_os_get_root_pointer(void) { return table_base; }
void *acpi_os_map_memory(acpi_physical_address addr, acpi_size bytes)
{
    if (!image || addr < table_base || !bytes || bytes > image_bytes ||
        addr - table_base > image_bytes - bytes) return NULL;
    return (char *)image + (addr - table_base);
}
void acpi_os_unmap_memory(void *p, acpi_size bytes) {}

static acpi_status region_setup(acpi_handle handle, u32 function, void *ctx, void **region)
{
    *region = function == ACPI_REGION_ACTIVATE ? handle : NULL;
    return AE_OK;
}
static struct power_video_byte *model_bytes;
static size_t model_count;
static bool model_nvs_writes;

static int set_model_byte(uint64_t address, uint8_t value)
{
    for (size_t i = 0; i < model_count; ++i)
        if (model_bytes[i].address == address) { model_bytes[i].value = value; return 0; }
    if (model_count >= SIZE_MAX / sizeof(*model_bytes) - 1) return -ENOMEM;
    void *more = realloc(model_bytes, (model_count + 1) * sizeof(*model_bytes));
    if (!more) return -ENOMEM;
    model_bytes = more;
    model_bytes[model_count++] = (struct power_video_byte){address, value};
    return 0;
}

static void overlay_model(uint64_t addr, unsigned width, u64 *value)
{
    for (size_t i = 0; i < model_count; ++i) {
        if (model_bytes[i].address < addr || model_bytes[i].address - addr >= width / 8) continue;
        unsigned shift = 8 * (model_bytes[i].address - addr);
        *value = (*value & ~(UINT64_C(255) << shift)) | ((uint64_t)model_bytes[i].value << shift);
    }
}

static acpi_status read_region(u32 function, acpi_physical_address addr, u32 width,
                              u64 *value, void *ctx, void *region)
{
    const struct power_discovery *ops = ctx;
    union acpi_operand_object *obj = region;
    if (!obj || !value ||
        (width != 8 && width != 16 && width != 32 && width != 64)) return AE_ACCESS;
    struct power_extent e = {obj->region.address, obj->region.length};
    if (addr < e.address || width/8 > e.bytes || addr - e.address > e.bytes - width/8)
        return AE_ACCESS;
    /* Replay HID _INI in this interpreter without changing GPIO ownership
     * on the running machine. Only its own controller's _CRS windows qualify. */
    if (hid_gpio_windows && ops->read_mmio) {
        for (size_t i = 0; i < hid_gpio_windows->count; ++i) {
            struct power_extent r = hid_gpio_windows->data[i];
            if (e.address < r.address || e.bytes > r.bytes ||
                e.address - r.address > r.bytes - e.bytes) continue;
            uint64_t original;
            if (ops->read_mmio(ops->context, e, r, addr, width, &original)) return AE_ACCESS;
            if (function == ACPI_READ) {
                *value = original;
                overlay_model(addr, width, value);
                return AE_OK;
            }
            if (function != ACPI_WRITE || !r.writable) return AE_ACCESS;
            for (unsigned n = 0; n < width / 8; ++n)
                if (set_model_byte(addr + n, *value >> (8 * n))) return AE_NO_MEMORY;
            return AE_OK;
        }
    }
    if (function == ACPI_WRITE && model_nvs_writes) {
        /* OS selection writes describe this interpreter. Record exactly the
         * AML-produced NVS values, without writing shared firmware memory. */
        for (unsigned i = 0; i < width / 8; ++i) {
            uint8_t byte = *value >> (8 * i);
            if (ops->permit_store && !ops->video_state) {
                if (ops->permit_store(ops->context, e, addr + i, 255, byte, 1)) return AE_ACCESS;
            } else {
                uint64_t original;
                if (ops->read_nvs(ops->context, e, addr + i, 8, &original)) return AE_ACCESS;
            }
            if (set_model_byte(addr + i, byte)) return AE_NO_MEMORY;
        }
        return AE_OK;
    }
    if (function != ACPI_READ) return AE_ACCESS;
    bool absent;
    acpi_status pci = power_ecam_read(mcfg, obj, addr, width, value, &absent);
    if (absent && ops->absent_pci_id && ops->absent_pci_id(ops->context, addr, width))
        return AE_NO_MEMORY;
    if (pci != AE_NOT_EXIST) return pci;
    if (ops->read_nvs(ops->context, e, addr, width, value)) return AE_ACCESS;
    overlay_model(addr, width, value);
    return AE_OK;
}

static acpi_status add_region(struct region_list *list, struct power_extent e)
{
    if (!e.bytes || e.address > UINT64_MAX - e.bytes) return AE_BAD_ADDRESS;
    for (size_t i = 0; i < list->count; i++)
        if (list->data[i].address == e.address && list->data[i].bytes == e.bytes) {
            list->data[i].writable &= e.writable;
            return AE_OK;
        }
    if (list->count >= SIZE_MAX/sizeof(e) - 1) return AE_LIMIT;
    void *p = realloc(list->data, (list->count + 1)*sizeof(e));
    if (!p) return AE_NO_MEMORY;
    list->data = p;
    list->data[list->count++] = e;
    return AE_OK;
}
static acpi_status collect_region(acpi_handle h, u32 level, void *ctx, void **ret)
{
    union acpi_operand_object *obj = acpi_ns_get_attached_object(h);
    if (!obj || obj->region.space_id != ACPI_ADR_SPACE_SYSTEM_MEMORY ||
        ACPI_FAILURE(acpi_ds_get_region_arguments(obj))) return AE_OK;
    return add_region(ctx, (struct power_extent){obj->region.address, obj->region.length});
}
struct ec_match {
    struct acpi_table_ecdt *table;
    acpi_handle expected, found;
    bool ambiguous;
};
struct ec_ports { u64 ports[2]; unsigned count; };
static acpi_status ec_io(struct acpi_resource *r, void *ctx)
{
    struct ec_ports *p = ctx;
    u64 address;
    if (r->type == ACPI_RESOURCE_TYPE_IO && r->data.io.address_length == 1 &&
        r->data.io.minimum == r->data.io.maximum)
        address = r->data.io.minimum;
    else if (r->type == ACPI_RESOURCE_TYPE_FIXED_IO && r->data.fixed_io.address_length == 1)
        address = r->data.fixed_io.address;
    else if (r->type == ACPI_RESOURCE_TYPE_END_TAG) return AE_OK;
    else return AE_BAD_DATA;
    if (p->count == 2) return AE_BAD_DATA;
    p->ports[p->count++] = address;
    return AE_OK;
}
static acpi_status find_ec(acpi_handle h, u32 level, void *ctx, void **ret)
{
    struct ec_match *match = ctx;
    if (match->expected && h != match->expected) return AE_OK;
    struct ec_ports p = {0};
    union acpi_object gpe;
    struct acpi_buffer buf = {sizeof(gpe), &gpe};
    if (ACPI_FAILURE(acpi_walk_resources(h, "_CRS", ec_io, &p)) || p.count != 2 ||
        p.ports[0] != match->table->data.address || p.ports[1] != match->table->control.address ||
        ACPI_FAILURE(acpi_evaluate_object(h, "_GPE", NULL, &buf)) ||
        gpe.type != ACPI_TYPE_INTEGER || gpe.integer.value != match->table->gpe) return AE_OK;
    /* No shared FACS is granted. An EC that requires firmware arbitration
     * cannot use this provider's private interpreter mutex. */
    acpi_handle glk;
    acpi_status status = acpi_get_handle(h, "_GLK", &glk);
    if (status != AE_NOT_FOUND) {
        union acpi_object lock;
        struct acpi_buffer output = {sizeof(lock), &lock};
        if (ACPI_FAILURE(status) ||
            ACPI_FAILURE(acpi_evaluate_object(glk, NULL, NULL, &output)) ||
            lock.type != ACPI_TYPE_INTEGER || lock.integer.value)
            return AE_SUPPORT;
    }
    if (match->found) match->ambiguous = true;
    match->found = h;
    return AE_OK;
}
static acpi_status memory_resource(struct acpi_resource *r, void *ctx)
{
    if (r->type != ACPI_RESOURCE_TYPE_FIXED_MEMORY32 || !r->data.fixed_memory32.address_length) return AE_OK;
    return add_region(ctx, (struct power_extent){r->data.fixed_memory32.address,
                                                 r->data.fixed_memory32.address_length,
                                                 r->data.fixed_memory32.write_protect == ACPI_READ_WRITE_MEMORY});
}
static acpi_status motherboard(acpi_handle h, u32 level, void *ctx, void **ret)
{
    /* Commit only successfully evaluated _CRS results. Another motherboard
     * resource device may depend on PCI or unsupported address spaces. */
    struct region_list current = {0};
    acpi_status s = acpi_walk_resources(h, "_CRS", memory_resource, &current);
    if (ACPI_SUCCESS(s)) {
        for (size_t i = 0; i < current.count; i++) {
            s = add_region(ctx, current.data[i]);
            if (ACPI_FAILURE(s)) break;
        }
    } else if (s != AE_NO_MEMORY && s != AE_LIMIT) s = AE_OK;
    free(current.data);
    return s;
}

static acpi_status pci_integer(acpi_handle h, const char *name, u64 *value)
{
    union acpi_object result;
    struct acpi_buffer buffer = {sizeof(result), &result};
    acpi_status status = acpi_evaluate_object_typed(h, (char *)name, NULL, &buffer, ACPI_TYPE_INTEGER);
    if (ACPI_SUCCESS(status)) *value = result.integer.value;
    return status;
}

/* Only fixed positive-decode producer windows with an identity translation
 * can contain a directly mapped PCI BAR. Return the complete list only if
 * ACPICA successfully walks the root's entire resource buffer. */
static acpi_status pci_memory_window(struct acpi_resource *resource, void *ctx)
{
    struct acpi_resource_address64 r;
    if (ACPI_FAILURE(acpi_resource_to_address64(resource, &r)) ||
        r.resource_type != ACPI_MEMORY_RANGE || r.producer_consumer != ACPI_PRODUCER ||
        r.decode != ACPI_POS_DECODE || !r.min_address_fixed || !r.max_address_fixed ||
        r.address.translation_offset || !r.address.address_length ||
        r.address.maximum < r.address.minimum ||
        r.address.maximum - r.address.minimum != r.address.address_length - 1)
        return AE_OK;
    return add_region(ctx, (struct power_extent){r.address.minimum, r.address.address_length,
                                                r.info.mem.write_protect == ACPI_READ_WRITE_MEMORY});
}

/* The bootstrap allocator only consumes windows above 4 GiB. Smaller
 * memory/IO descriptors cannot reserve an address there. A translated
 * address descriptor is ambiguous without its parent bus mapping. */
static acpi_status reserved_high_memory(struct acpi_resource *r, void *ctx)
{
    struct acpi_address64_attribute a;
    if (r->type == ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64) {
        if (r->data.ext_address64.resource_type != ACPI_MEMORY_RANGE) return AE_OK;
        a = r->data.ext_address64.address;
    } else {
        struct acpi_resource_address64 descriptor;
        if (ACPI_FAILURE(acpi_resource_to_address64(r, &descriptor)) ||
            descriptor.resource_type != ACPI_MEMORY_RANGE) return AE_OK;
        a = descriptor.address;
    }
    if (!a.address_length) return AE_OK;
    if (a.translation_offset || a.maximum < a.minimum) return AE_BAD_ADDRESS;
    /* A variable descriptor can place its base anywhere up to maximum.
     * Cover the last possible byte even for a min == max base constraint. */
    if (a.address_length > UINT64_MAX - a.maximum) return AE_LIMIT;
    uint64_t limit = a.maximum + a.address_length;
    if (limit <= (UINT64_C(1) << 32)) return AE_OK;
    return add_region(ctx, (struct power_extent){a.minimum, limit - a.minimum, 0});
}

static acpi_status reserved_device(acpi_handle h, u32 depth, void *ctx, void **ret)
{
    return acpi_walk_resources(h, "_CRS", reserved_high_memory, ctx);
}

static void report_free_windows(const struct power_discovery *ops, unsigned segment, unsigned bus,
    unsigned devfn, struct power_extent window, const struct region_list *reserved)
{
    /* Emit disjoint subranges. A reservation may straddle a window boundary
     * or overlap another resource, so re-evaluate coverage at each step. */
    uint64_t pos = window.address, end = pos + window.bytes;
    while (pos < end) {
        uint64_t occupied_end = pos, next = end;
        for (size_t i = 0; i < reserved->count; ++i) {
            struct power_extent r = reserved->data[i];
            uint64_t limit = r.address + r.bytes;
            if (r.address <= pos && pos < limit && limit > occupied_end) occupied_end = limit;
            if (r.address > pos && r.address < next) next = r.address;
        }
        if (occupied_end > pos) pos = occupied_end;
        else {
            ops->root_window(ops->context, segment, bus, devfn,
                (struct power_extent){pos, next - pos, window.writable});
            pos = next;
        }
    }
}

struct pci_route_audit {
    acpi_handle root;
    const struct power_discovery *ops;
    unsigned segment, bus, slot, function, pin;
    uint32_t gsi;
};

/* A bridge may route downstream traffic even if its own Interrupt Pin is
 * zero. Treat an additional firmware route as a possible sharer. Only the
 * target slot's wildcard entry can be narrowed using same-slot functions. */
static acpi_status audit_routing_device(acpi_handle device, u32 depth, void *context, void **ret)
{
    struct pci_route_audit *audit = context;
    acpi_handle method;
    acpi_status status = acpi_get_handle(device, "_PRT", &method);
    if (status == AE_NOT_FOUND) return AE_OK;
    if (ACPI_FAILURE(status)) return status;
    struct acpi_buffer table = {ACPI_ALLOCATE_BUFFER, NULL};
    status = acpi_get_irq_routing_table(device, &table);
    if (ACPI_FAILURE(status)) return status;
    const unsigned char *p = table.pointer;
    size_t left = table.length;
    status = AE_BAD_DATA;
    while (left >= sizeof(struct acpi_pci_routing_table)) {
        const struct acpi_pci_routing_table *r = (const void *)p;
        if (!r->length) { status = AE_OK; break; }
        if (r->length < sizeof(*r) || r->length > left || r->length % 8 || r->pin >= 4) break;
        if (r->source[0]) break;
        if (r->source_index == audit->gsi) {
            unsigned fn = r->address & 0xffff;
            if (device != audit->root || r->address >> 16 != audit->slot ||
                r->pin + 1 != audit->pin || (fn != audit->function && fn != 0xffff)) break;
            if (fn == 0xffff) {
                for (unsigned sibling = 0; sibling < 8; ++sibling) {
                    uint64_t vendor, pin, class_code;
                    if (sibling == audit->function) continue;
                    if (audit->ops->read_pci(audit->ops->context, audit->segment, audit->bus,
                        audit->slot, sibling, 0, 16, &vendor)) goto done;
                    if (vendor == 0xffff) continue;
                    if (audit->ops->read_pci(audit->ops->context, audit->segment, audit->bus,
                        audit->slot, sibling, 0x0b, 8, &class_code) || class_code == 6 ||
                        audit->ops->read_pci(audit->ops->context, audit->segment, audit->bus,
                        audit->slot, sibling, 0x3d, 8, &pin) || pin == audit->pin) goto done;
                }
            }
        }
        left -= r->length;
        p += r->length;
    }
done:
    ACPI_FREE(table.pointer);
    return status;
}

/* ACPICA normalizes _PRT into aligned variable-length records. Only a
 * unique direct pin assignment is usable without resolving a link's _CRS. */
static void discover_controller_intx(acpi_handle root, const struct power_discovery *ops,
                                     unsigned segment, unsigned bus, unsigned slot, unsigned fn)
{
    uint64_t live_pin = 0;
    /* The bootstrap owner must inspect routing before claiming the function.
     * Its snapshot may contain only the ID until BAR placement is complete.
     * Keep all four pin candidates distinct until the owner reads INT_PIN. */
    bool have_pin = !ops->read_pci(ops->context, segment, bus, slot, fn, 0x3d, 8, &live_pin);
    if (have_pin && (live_pin < 1 || live_pin > 4)) return;
    struct acpi_buffer table = {ACPI_ALLOCATE_BUFFER, NULL};
    if (ACPI_FAILURE(acpi_get_irq_routing_table(root, &table))) return;
    const unsigned char *bytes = table.pointer;
    size_t remaining = table.length;
    unsigned matches[4] = {0};
    uint32_t gsi[4] = {0};
    bool direct[4] = {false};
    while (remaining >= sizeof(struct acpi_pci_routing_table)) {
        const struct acpi_pci_routing_table *r = (const void *)bytes;
        if (!r->length) {
            for (unsigned pin = 0; pin < 4; ++pin) {
                if (matches[pin] != 1 || !direct[pin] || (have_pin && live_pin != pin + 1)) continue;
                if (have_pin) {
                    char message[112];
                    snprintf(message, sizeof(message), "PCI _PRT %04x:%02x:%02x.%u INT%c GSI=%u",
                             segment, bus, slot, fn, (int)('A' + pin), gsi[pin]);
                    power_namespace_log(message);
                }
                if (!ops->pci_intx && !have_pin) continue;
                struct pci_route_audit audit = {root, ops, segment, bus, slot, fn, pin + 1, gsi[pin]};
                acpi_status status = acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT,
                    ACPI_UINT32_MAX, audit_routing_device, NULL, &audit, NULL);
                if (ACPI_FAILURE(status)) {
                    power_namespace_log("PCI INTx exclusivity unproven");
                    continue;
                }
                power_namespace_log("PCI INTx route has no other namespace routing entry");
                if (ops->pci_intx) ops->pci_intx(ops->context, segment, bus,
                    slot << 3 | fn, pin + 1, gsi[pin]);
            }
            break;
        }
        if (r->length < sizeof(*r) || r->length > remaining || r->length % 8 || r->pin >= 4) break;
        if ((r->address >> 16) == slot && ((r->address & 0xffff) == 0xffff ||
            (r->address & 0xffff) == fn)) {
            ++matches[r->pin];
            direct[r->pin] = !r->source[0];
            gsi[r->pin] = r->source_index;
        }
        remaining -= r->length;
        bytes += r->length;
    }
    ACPI_FREE(table.pointer);
}

struct hid_gpio_link {
    acpi_handle device, controller;
};

static acpi_status find_hid_gpio(struct acpi_resource *r, void *arg)
{
    struct hid_gpio_link *link = arg;
    if (r->type != ACPI_RESOURCE_TYPE_GPIO || r->data.gpio.connection_type != ACPI_RESOURCE_GPIO_TYPE_INT)
        return AE_OK;
    if (link->controller || !r->data.gpio.pin_table_length || !r->data.gpio.resource_source.string_ptr)
        return AE_BAD_DATA;
    return acpi_get_handle(link->device, r->data.gpio.resource_source.string_ptr, &link->controller);
}

static acpi_status gpio_window(struct acpi_resource *r, void *arg)
{
    struct power_gpio_resources *gpio = arg;
    if (r->type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        const struct acpi_resource_extended_irq *irq = &r->data.extended_irq;
        if (gpio->have_irq || irq->interrupt_count != 1 || irq->producer_consumer != ACPI_CONSUMER ||
            irq->resource_source.string_length) return AE_BAD_DATA;
        gpio->have_irq = 1;
        gpio->gsi = irq->interrupts[0];
        gpio->level = irq->triggering == ACPI_LEVEL_SENSITIVE;
        gpio->low = irq->polarity == ACPI_ACTIVE_LOW;
        gpio->shared = irq->shareable == ACPI_SHARED;
        return AE_OK;
    }
    if (r->type == ACPI_RESOURCE_TYPE_END_TAG) return AE_OK;
    if (r->type != ACPI_RESOURCE_TYPE_FIXED_MEMORY32 || gpio->count == POWER_GPIO_WINDOWS)
        return AE_BAD_DATA;
    const struct acpi_resource_fixed_memory32 *w = &r->data.fixed_memory32;
    if (!w->address || !w->address_length || (w->address | w->address_length) % 4096 ||
        w->write_protect != ACPI_READ_WRITE_MEMORY) return AE_BAD_DATA;
    uint64_t end = (uint64_t)w->address + w->address_length;
    if (end > (UINT64_C(1) << 32)) return AE_BAD_DATA;
    for (unsigned i = 0; i < gpio->count; ++i) {
        struct power_extent previous = gpio->windows[i];
        if (w->address < previous.address + previous.bytes && previous.address < end)
            return AE_BAD_DATA;
    }
    gpio->windows[gpio->count++] = (struct power_extent){w->address, w->address_length, 1};
    return AE_OK;
}

struct gpio_irq_audit {
    acpi_handle controller;
    uint32_t gsi;
};

static acpi_status audit_irq_resource(struct acpi_resource *resource, void *arg)
{
    struct gpio_irq_audit *audit = arg;
    if (resource->type == ACPI_RESOURCE_TYPE_IRQ) {
        struct acpi_resource_irq *irq = &resource->data.irq;
        for (unsigned i = 0; i < irq->interrupt_count; ++i)
            if (irq->interrupts[i] == audit->gsi) return AE_ALREADY_EXISTS;
    } else if (resource->type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        struct acpi_resource_extended_irq *irq = &resource->data.extended_irq;
        if (irq->producer_consumer != ACPI_CONSUMER) return AE_OK;
        for (unsigned i = 0; i < irq->interrupt_count; ++i)
            if (irq->interrupts[i] == audit->gsi) return AE_ALREADY_EXISTS;
    }
    return AE_OK;
}

static acpi_status audit_gpio_peer(acpi_handle device, u32 depth, void *arg, void **ret)
{
    struct gpio_irq_audit *audit = arg;
    if (device == audit->controller) return AE_OK;
    acpi_handle method;
    acpi_status status = acpi_get_handle(device, "_CRS", &method);
    if (status == AE_NOT_FOUND) return AE_OK;
    if (ACPI_FAILURE(status)) return status;
    u64 sta;
    status = pci_integer(device, "_STA", &sta);
    if (ACPI_SUCCESS(status) && !(sta & (ACPI_STA_DEVICE_PRESENT | ACPI_STA_DEVICE_FUNCTIONING)))
        return AE_OK;
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) goto failed;
    status = acpi_walk_resources(device, "_CRS", audit_irq_resource, audit);
    if (ACPI_FAILURE(status)) {
failed: ;
        struct acpi_buffer path = {ACPI_ALLOCATE_BUFFER, NULL};
        if (ACPI_SUCCESS(acpi_get_name(device, ACPI_FULL_PATHNAME, &path))) {
            char message[192];
            snprintf(message, sizeof(message), "GPIO IRQ peer %s: %s", (char *)path.pointer, acpi_format_exception(status));
            power_namespace_log(message);
            ACPI_FREE(path.pointer);
        }
    }
    return status;
}

static bool hid_gpio_resources(acpi_handle device, struct power_gpio_resources *gpio)
{
    struct hid_gpio_link link = {.device = device};
    if (ACPI_FAILURE(acpi_walk_resources(device, "_CRS", find_hid_gpio, &link)) ||
        !link.controller) return false;
    struct acpi_device_info *info;
    if (ACPI_FAILURE(acpi_get_object_info(link.controller, &info))) return false;
    bool supported = (info->valid & ACPI_VALID_HID) && info->hardware_id.string &&
        (!strcmp(info->hardware_id.string, "INT34C5") || !strcmp(info->hardware_id.string, "INT34C6"));
    ACPI_FREE(info);
    if (!supported || ACPI_FAILURE(acpi_walk_resources(link.controller, "_CRS", gpio_window, gpio)) ||
        !gpio->count || !gpio->have_irq || !gpio->level || !gpio->low) return false;
    struct gpio_irq_audit peers = {link.controller, gpio->gsi};
    struct pci_route_audit pci = {.gsi = gpio->gsi};
    gpio->irq_audited = ACPI_SUCCESS(acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT,
        ACPI_UINT32_MAX, audit_gpio_peer, NULL, &peers, NULL)) &&
        ACPI_SUCCESS(acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX,
        audit_routing_device, NULL, &pci, NULL));
    return true;
}

/* Match a controller directly below a PCI root. Downstream bridges need
 * their secondary bus numbers before their children can be matched. */
static acpi_status identify_i2c_hid(acpi_handle device, u32 depth, void *ctx, void **ret)
{
    acpi_handle controller, root;
    struct acpi_device_info *info;
    if (ACPI_FAILURE(acpi_get_parent(device, &controller)) ||
        ACPI_FAILURE(acpi_get_parent(controller, &root)) ||
        ACPI_FAILURE(acpi_get_object_info(root, &info))) return AE_OK;
    bool root_bridge = info->flags & ACPI_PCI_ROOT_BRIDGE;
    ACPI_FREE(info);
    if (!root_bridge) return AE_OK;
    u64 address, segment = 0, bus = 0;
    if (ACPI_FAILURE(pci_integer(controller, "_ADR", &address))) return AE_OK;
    acpi_status seg_status = pci_integer(root, "_SEG", &segment);
    acpi_status bus_status = pci_integer(root, "_BBN", &bus);
    if ((ACPI_FAILURE(seg_status) && seg_status != AE_NOT_FOUND) ||
        (ACPI_FAILURE(bus_status) && bus_status != AE_NOT_FOUND) ||
        segment > UINT16_MAX || bus > UINT8_MAX ||
        (address >> 16) > 31 || (address & 0xffff) > 7) return AE_OK;

    struct acpi_buffer path = {ACPI_ALLOCATE_BUFFER, NULL};
    const struct power_discovery *ops = ctx;
    unsigned slot = address >> 16, fn = address & 7;
    uint64_t id;
    if (ops->read_pci && !ops->read_pci(ops->context, segment, bus, slot, fn, 0, 32, &id) &&
        (id & 0xffff) != 0xffff && ACPI_SUCCESS(acpi_get_name(device, ACPI_FULL_PATHNAME, &path))) {
        char message[256];
        snprintf(message, sizeof(message), "HID-over-I2C companion %s controller %04x:%02x:%02x.%u [%04x:%04x]",
            (char *)path.pointer, (unsigned)segment, (unsigned)bus, slot, fn,
            (unsigned)id & 0xffff, (unsigned)(id >> 16));
        power_namespace_log(message);
        discover_controller_intx(root, ops, segment, bus, slot, fn);
        if (ops->i2c_hid) ops->i2c_hid(ops->context, segment, bus, (slot << 3) | fn);
        ACPI_FREE(path.pointer);
        if (ops->found || ops->gpio) {
            model_nvs_writes = true;
            (void)acpi_evaluate_object(root, "_INI", NULL, NULL);
            model_nvs_writes = false;
            struct power_gpio_resources gpio = {0};
            struct region_list regions = {0};
            if (hid_gpio_resources(device, &gpio)) {
                regions.data = gpio.windows;
                regions.count = gpio.count;
                hid_gpio_windows = &regions;
                if (ops->gpio) ops->gpio(ops->context, &gpio);
                snprintf(message, sizeof(message), "HID GPIO controller resources=%u GSI=%u level=%u low=%u shared=%u irq_audited=%u",
                    gpio.count, gpio.gsi, gpio.level, gpio.low, gpio.shared, gpio.irq_audited);
                power_namespace_log(message);
            }
            if (ops->found) {
                acpi_status ini = acpi_evaluate_object(device, "_INI", NULL, NULL);
                struct acpi_buffer crs = {ACPI_ALLOCATE_BUFFER, NULL};
                acpi_status resources = acpi_get_current_resources(device, &crs);
                if (ACPI_SUCCESS(resources)) ACPI_FREE(crs.pointer);
                snprintf(message, sizeof(message), "HID resource discovery _INI=%s _CRS=%s",
                         acpi_format_exception(ini), acpi_format_exception(resources));
                power_namespace_log(message);
            }
            hid_gpio_windows = NULL;
        }
        struct region_list windows = {0};
        acpi_status status = acpi_walk_resources(root, "_CRS", pci_memory_window, &windows);
        struct region_list exclusions = {0};
        if (ops->root_window && ACPI_SUCCESS(status))
            status = acpi_get_devices("PNP0C01", reserved_device, &exclusions, NULL);
        if (ops->root_window && ACPI_SUCCESS(status))
            status = acpi_get_devices("PNP0C02", reserved_device, &exclusions, NULL);
        if (ACPI_SUCCESS(status)) {
            /* Legacy VGA/ROM decodes below 1 MiB already have users.
             * Never offer their pages as space for an unassigned BAR. */
            size_t usable = 0;
            for (size_t i = 0; i < windows.count; ++i) {
                struct power_extent e = windows.data[i];
                if (e.address < 0x100000 || !e.writable) continue;
                ++usable;
                if (ops->root_window) report_free_windows(ops, segment, bus, (slot << 3) | fn, e, &exclusions);
                snprintf(message, sizeof(message), "PCI root %04x:%02x MMIO window base=%#llx bytes=%#llx",
                    (unsigned)segment, (unsigned)bus, (unsigned long long)e.address,
                    (unsigned long long)e.bytes);
                power_namespace_log(message);
            }
            if (!usable) power_namespace_log("PCI root has no writable non-legacy MMIO window");
        } else {
            snprintf(message, sizeof(message), "PCI root _CRS failed: %s", acpi_format_exception(status));
            power_namespace_log(message);
        }
        free(exclusions.data);
        free(windows.data);
    }
    return AE_OK;
}

int power_select_ioapic(const struct power_discovery *ops);
/* ACPI video output addresses can be methods that populate the NVS
 * selectors later consulted by an EC brightness notification. Replay the
 * namespace scan against the private NVS overlay, as for root _INI. */
static acpi_status discover_output_address(acpi_handle device, u32 depth,
                                          void *context, void **result)
{
    u64 address = 0;
    acpi_status status = pci_integer(device, "_ADR", &address);
    acpi_handle bcl;
    if (ACPI_SUCCESS(acpi_get_handle(device, "_BCL", &bcl))) {
        char text[104];
        snprintf(text, sizeof(text), "video output %.4s _ADR=%#llx %s",
            ((struct acpi_namespace_node *)device)->name.ascii,
            (unsigned long long)address, acpi_format_exception(status));
        power_namespace_log(text);
    }
    return status == AE_NO_MEMORY ? status : AE_OK;
}

static acpi_status discover_video_outputs(acpi_handle bus, u32 depth,
                                         void *context, void **result)
{
    acpi_handle dod;
    if (ACPI_FAILURE(acpi_get_handle(bus, "_DOD", &dod))) return AE_OK;
    model_nvs_writes = true;
    struct acpi_buffer list = {ACPI_ALLOCATE_BUFFER, NULL};
    acpi_status dod_status = acpi_evaluate_object(bus, "_DOD", NULL, &list);
    union acpi_object *outputs = list.pointer;
    if (ACPI_SUCCESS(dod_status) && outputs && outputs->type == ACPI_TYPE_PACKAGE) {
        for (u32 i = 0; i < outputs->package.count; ++i) {
            union acpi_object *item = &outputs->package.elements[i];
            if (item->type == ACPI_TYPE_INTEGER) {
                char text[72];
                snprintf(text, sizeof(text), "ACPI video _DOD[%u]=%#llx", i,
                    (unsigned long long)item->integer.value);
                power_namespace_log(text);
            }
        }
    } else {
        power_namespace_log(acpi_format_exception(dod_status));
    }
    ACPI_FREE(list.pointer);
    acpi_status status = acpi_walk_namespace(ACPI_TYPE_DEVICE, bus, 1,
        discover_output_address, NULL, NULL, NULL);
    model_nvs_writes = false;
    return status;
}

int power_trace_video_queries(acpi_handle ec, const struct power_discovery *ops);
int power_trace_stores(acpi_handle ec, const struct power_discovery *ops);

int power_discover(const void *snapshot, size_t bytes, const struct power_discovery *ops)
{
    struct region_list regions = {0}, reserved = {0};
    struct acpi_table_header *ecdt = NULL;
    struct ec_match match = {0};
    if (!ops || !ops->read_nvs || (!ops->found && !ops->root_window && !ops->video_state) || image) return -EINVAL;
    int error = kobox_power_tables_build(snapshot, bytes, NULL, 0, 0, &image_bytes);
    if (error) return error;
    image = malloc(image_bytes);
    if (!image) return -ENOMEM;
    error = kobox_power_tables_build(snapshot, bytes, image, image_bytes, table_base, &image_bytes);
    if (error) goto out;
    active_ops = ops;
    error = -EIO;
    if (ACPI_FAILURE(acpi_initialize_subsystem())) goto out;
    if (ACPI_FAILURE(acpi_initialize_tables(NULL, 16, TRUE))) goto terminate;
    struct acpi_table_header *pci_table = NULL;
    acpi_status status = acpi_get_table(ACPI_SIG_MCFG, 1, &pci_table);
    if (ACPI_SUCCESS(status)) mcfg = (void *)pci_table;
    else if (status != AE_NOT_FOUND) goto terminate;
    if (ACPI_FAILURE(acpi_install_address_space_handler(ACPI_ROOT_OBJECT, ACPI_ADR_SPACE_SYSTEM_MEMORY,
            read_region, region_setup, (void *)ops)) ||
        ACPI_FAILURE(acpi_load_tables())) goto terminate;
    if (!ops->found) {
        if (power_select_ioapic(ops)) goto terminate;
        error = ACPI_SUCCESS(acpi_get_devices("PNP0C50", identify_i2c_hid, (void *)ops, NULL)) ? 0 : -EIO;
        goto terminate;
    }
    if (ACPI_FAILURE(acpi_get_table(ACPI_SIG_ECDT, 1, &ecdt))) goto terminate;
    const char *id = (const char *)((struct acpi_table_ecdt *)ecdt)->id;
    size_t offset = (const char *)id - (const char *)ecdt;
    if (offset >= ecdt->length || !memchr(id, 0, ecdt->length - offset)) goto terminate;
    match.table = (struct acpi_table_ecdt *)ecdt;
    if (match.table->control.space_id != ACPI_ADR_SPACE_SYSTEM_IO ||
        match.table->data.space_id != ACPI_ADR_SPACE_SYSTEM_IO) goto terminate;
    if (id[0] && (id[0] != '\\' || ACPI_FAILURE(acpi_get_handle(NULL, (char *)id, &match.expected))))
        goto terminate;
    if (ACPI_FAILURE(acpi_get_devices("PNP0C09", find_ec, &match, NULL)) ||
        !match.found || match.ambiguous) goto terminate;
    if (ops->video_state) {
        status = acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT,
            ACPI_UINT32_MAX, discover_video_outputs, NULL, NULL, NULL);
        if (ACPI_SUCCESS(status) && !power_trace_video_queries(match.found, ops)) {
            *ops->video_state = (struct power_video_state){model_bytes, model_count};
            model_bytes = NULL;
            error = 0;
        }
        goto terminate;
    }
    if (ACPI_FAILURE(acpi_walk_namespace(ACPI_TYPE_REGION, match.found, ACPI_UINT32_MAX,
            collect_region, NULL, &regions, NULL)) ||
        ACPI_FAILURE(acpi_get_devices("PNP0C02", motherboard, &reserved, NULL))) goto terminate;
    error = -ENODEV;
    for (size_t i = 0; i < regions.count; i++) {
        struct power_extent e = regions.data[i];
        for (size_t j = 0; j < reserved.count; j++) {
            struct power_extent r = reserved.data[j];
            if (e.address < r.address || e.bytes > r.bytes || e.address - r.address > r.bytes - e.bytes)
                continue;
            /* A narrower read-only motherboard descriptor can overlap the
             * enclosing resource. Keep the EC window read-only in that case. */
            for (size_t k = 0; r.writable && k < reserved.count; k++) {
                struct power_extent other = reserved.data[k];
                if (!other.writable && other.address < e.address + e.bytes &&
                    e.address < other.address + other.bytes)
                    r.writable = false;
            }
            error = ops->found(ops->context, e, r);
            if (error) goto terminate;
            break;
        }
    }
    if (!error) error = power_select_ioapic(ops);
    if (!error) {
        acpi_status scan = acpi_get_devices("PNP0C50", identify_i2c_hid, (void *)ops, NULL);
        if (ACPI_FAILURE(scan))
            power_namespace_log(acpi_format_exception(scan));
    }
    if (!error && ops->permit_store &&
        ACPI_FAILURE(acpi_walk_namespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT,
            ACPI_UINT32_MAX, discover_video_outputs, NULL, NULL, NULL)))
        error = -ENOMEM;
    if (!error && ops->permit_store) {
        power_namespace_log("EC resources matched; evaluating _REG and notification methods");
        error = power_trace_stores(match.found, ops);
    }
terminate:
    if (mcfg) acpi_put_table(&mcfg->header);
    mcfg = NULL;
    if (ecdt) acpi_put_table(ecdt);
    acpi_terminate();
out:
    free(model_bytes);
    model_bytes = NULL;
    model_count = 0;
    active_ops = NULL;
    free(regions.data);
    free(reserved.data);
    free(image);
    image = NULL;
    return error;
}
