/* SPDX-License-Identifier: GPL-2.0-only */
#include "discovery.h"
#include <acpi/acpi.h>
#include "accommon.h"
#include "acdispat.h"
#include "acinterp.h"
#include "acnamesp.h"
#include "acevents.h"
#include "amlcode.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct observed_store {
    struct power_extent region;
    uint64_t address;
    uint8_t mask, value, private_only;
};
struct method_trace {
    acpi_handle ec, battery, ac, video_target;
    int notified_battery, notified_ac, video, notified_video;
    struct observed_store *stores;
    size_t count;
    const struct power_discovery *ops;
};
static struct method_trace *current;

typeof(acpi_ex_write_data_to_field) __real_acpi_ex_write_data_to_field;
acpi_status __wrap_acpi_ex_write_data_to_field(union acpi_operand_object *src,
    union acpi_operand_object *dst, union acpi_operand_object **result)
{
    if (!current) return __real_acpi_ex_write_data_to_field(src, dst, result);
    if (!dst || dst->common.type != ACPI_TYPE_LOCAL_REGION_FIELD ||
        !src || src->common.type != ACPI_TYPE_INTEGER) return AE_ACCESS;
    union acpi_operand_object *region = dst->field.region_obj;
    if (!region || ACPI_FAILURE(acpi_ds_get_region_arguments(region))) return AE_ACCESS;
    unsigned bits = dst->field.bit_length, shift = dst->field.start_field_bit_offset;
    if (!bits || bits > 8 || shift > 8 - bits || dst->field.access_byte_width != 1 ||
        dst->field.base_byte_offset >= region->region.length ||
        dst->field.base_byte_offset > UINT64_MAX - region->region.address) return AE_ACCESS;
    uint64_t address = region->region.address + dst->field.base_byte_offset;
    if (region->region.space_id == ACPI_ADR_SPACE_SYSTEM_IO && address == 0x80) return AE_OK;
    /* A locked GNVS field can be modeled as a private whole-byte assignment.
     * The owner must reject it for physical MMIO: the sandbox's ACPI global
     * lock does not synchronize a physical read-modify-write with firmware. */
    const int locked = !!(dst->field.field_flags & AML_FIELD_LOCK_RULE_MASK);
    if ((locked && bits != 8) || region->region.space_id != ACPI_ADR_SPACE_SYSTEM_MEMORY ||
        (dst->field.field_flags & AML_FIELD_UPDATE_RULE_MASK) != AML_FIELD_UPDATE_PRESERVE)
        return AE_ACCESS;
    if (current->count >= SIZE_MAX / sizeof(*current->stores) - 1) return AE_LIMIT;
    void *p = realloc(current->stores, (current->count + 1) * sizeof(*current->stores));
    if (!p) return AE_NO_MEMORY;
    current->stores = p;
    uint8_t mask = ((1u << bits) - 1) << shift;
    current->stores[current->count++] = (struct observed_store){
        .region = {region->region.address, region->region.length}, .address = address,
        .private_only = locked, .mask = mask, .value = (src->integer.value << shift) & mask};
    return AE_OK;
}

typeof(acpi_ev_queue_notify_request) __real_acpi_ev_queue_notify_request;
acpi_status __wrap_acpi_ev_queue_notify_request(struct acpi_namespace_node *node, u32 event)
{
    if (!current) return __real_acpi_ev_queue_notify_request(node, event);
    if (current->video && (event == 0x86 || event == 0x87))
        current->video_target = node;
    if (node == current->battery && (event == 0x80 || event == 0x81)) current->notified_battery = 1;
    if (node == current->ac && event == 0x80) current->notified_ac = 1;
    return AE_OK;
}

struct child_search { acpi_handle ec, found; };
static acpi_status power_child(acpi_handle h, u32 level, void *arg, void **ret)
{
    struct child_search *s = arg;
    acpi_handle parent;
    if (ACPI_FAILURE(acpi_get_parent(h, &parent)) || parent != s->ec) return AE_OK;
    if (s->found) return AE_ALREADY_EXISTS;
    s->found = h;
    return AE_OK;
}

static acpi_status commit_stores(struct method_trace *trace)
{
    for (size_t i = 0; i < trace->count; i++) {
        const struct observed_store *s = &trace->stores[i];
        if (trace->ops->permit_store(trace->ops->context, s->region, s->address, s->mask, s->value, s->private_only))
            return AE_ACCESS;
    }
    return AE_OK;
}

static int hex_digit(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'); }

/* Inspect direct battery and AC notification candidates. The byte scan
 * limits speculative AML execution. Admission depends on actual Notify
 * target handles and successful execution with hardware stores intercepted. */
static acpi_status query(acpi_handle h, u32 level, void *arg, void **ret)
{
    struct method_trace *trace = arg;
    struct acpi_namespace_node *node = h;
    const char *n = node->name.ascii;
    if (n[0] != '_' || n[1] != 'Q' || !hex_digit(n[2]) || !hex_digit(n[3])) return AE_OK;
    union acpi_operand_object *method = acpi_ns_get_attached_object(node);
    if (!method || method->method.param_count || !method->method.aml_start) return AE_OK;
    struct acpi_namespace_node *bat = trace->battery, *ac = trace->ac;
    int bat_ref = 0, ac_ref = 0;
    for (size_t i = 0; i + 4 <= method->method.aml_length; i++) {
        const void *p = method->method.aml_start+i;
        if (bat && !memcmp(p, bat->name.ascii, 4)) bat_ref = 1;
        if (ac && !memcmp(p, ac->name.ascii, 4)) ac_ref = 1;
    }
    if (trace->video) {
        /* Limit speculative evaluation to AML containing a brightness notify
         * value. Only a real notification on a video output admits stores. */
        int candidate = 0;
        for (size_t i = 1; i < method->method.aml_length; ++i) {
            const u8 *aml = method->method.aml_start;
            if (aml[i-1] == AML_BYTE_OP && (aml[i] == 0x86 || aml[i] == 0x87)) candidate = 1;
        }
        if (!candidate) return AE_OK;
    } else if (!bat_ref && !ac_ref) return AE_OK;
    trace->video_target = NULL;
    trace->notified_video = 0;
    trace->notified_battery = trace->notified_ac = 0;
    trace->count = 0;
    acpi_status status = acpi_evaluate_object(h, NULL, NULL, NULL);
    if (status == AE_NO_MEMORY) return status;
    if (trace->video_target && ACPI_SUCCESS(status)) {
        acpi_handle method_handle, parent, outputs;
        trace->notified_video = ACPI_SUCCESS(acpi_get_handle(trace->video_target, "_BCL", &method_handle)) &&
            ACPI_SUCCESS(acpi_get_parent(trace->video_target, &parent)) &&
            ACPI_SUCCESS(acpi_get_handle(parent, "_DOD", &outputs));
    }
    if (trace->notified_video && trace->ops->diagnostic) {
        char name[] = "_Qxx video notification traced";
        memcpy(name, n, 4);
        trace->ops->diagnostic(trace->ops->context, name);
    }
    if (ACPI_SUCCESS(status) && (trace->notified_battery || trace->notified_ac || trace->notified_video))
        return commit_stores(trace);
    return AE_OK;
}

int power_trace_video_queries(acpi_handle ec, const struct power_discovery *ops)
{
    struct method_trace trace = {.ec = ec, .ops = ops, .video = 1};
    current = &trace;
    acpi_status status = acpi_walk_namespace(ACPI_TYPE_METHOD, ec, 1, query, NULL, &trace, NULL);
    current = NULL;
    free(trace.stores);
    return ACPI_SUCCESS(status) ? 0 : -EIO;
}

int power_select_ioapic(const struct power_discovery *ops)
{
    struct method_trace trace = {.ops = ops};
    current = &trace;
    /* The native SCI lease is an I/O APIC route. Let guest AML record that
     * model in its namespace and private NVS bytes, never program a second
     * interrupt controller or write shared hardware for this method. */
    union acpi_object model = {.integer = {ACPI_TYPE_INTEGER, 1}};
    struct acpi_object_list model_args = {1, &model};
    acpi_handle pic;
    acpi_status status = acpi_get_handle(NULL, "\\_PIC", &pic);
    if (ACPI_SUCCESS(status)) {
        status = acpi_evaluate_object(pic, NULL, &model_args, NULL);
        if (ACPI_SUCCESS(status)) {
            for (size_t i = 0; i < trace.count; ++i)
                trace.stores[i].private_only = 1;
            if (ops->permit_store) status = commit_stores(&trace);
        }
    } else if (status == AE_NOT_FOUND) {
        status = AE_OK;
    }
    current = NULL;
    free(trace.stores);
    return ACPI_SUCCESS(status) ? 0 : -EIO;
}

int power_trace_stores(acpi_handle ec, const struct power_discovery *ops)
{
    struct method_trace trace = {.ec = ec, .ops = ops};
    union acpi_object args[] = {{.integer = {ACPI_TYPE_INTEGER, ACPI_ADR_SPACE_EC}},
                                {.integer = {ACPI_TYPE_INTEGER, 1}}};
    struct acpi_object_list list = {2, args};
    current = &trace;
    acpi_status status;
    status = acpi_evaluate_object(ec, "_REG", &list, NULL);
    if (ACPI_SUCCESS(status)) status = commit_stores(&trace);
    if (status == AE_NOT_FOUND) status = AE_OK;
    struct child_search bat = {.ec = ec}, ac = {.ec = ec};
    if (ACPI_SUCCESS(status)) status = acpi_get_devices("PNP0C0A", power_child, &bat, NULL);
    if (ACPI_SUCCESS(status)) status = acpi_get_devices("ACPI0003", power_child, &ac, NULL);
    if (ACPI_SUCCESS(status) && bat.found && ac.found) {
        trace.battery = bat.found;
        trace.ac = ac.found;
        status = acpi_walk_namespace(ACPI_TYPE_METHOD, ec, 1, query, NULL, &trace, NULL);
    }
    current = NULL;
    free(trace.stores);
    return ACPI_SUCCESS(status) ? 0 : -EIO;
}
