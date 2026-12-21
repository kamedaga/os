/* SPDX-License-Identifier: MIT */
#include "device_grant.h"
#include <kobox2/pci_function_layout.h>
#include "../../abi/include/pacha/invoke.h"
#include <errno.h>
#include <string.h>

static int visible(const kb2_closure_manifest_t *manifest, const struct ph_device_authority *authority) {
    for (size_t i = 0; i < kb2_closure_manifest_binding_count(manifest); ++i) {
        kb2_closure_manifest_binding_t binding;
        if (kb2_closure_manifest_binding(manifest, i, &binding) != KB2_PROTOCOL_OK) return 0;
        if (binding.slot_id == authority->slot_id && binding.node_id == authority->node_id) return 1;
    }
    return 0;
}

static int select_handle(const kb2_resource_grant_t *grant,
    const struct ph_device_authority *authority, uint32_t *index) {
    static const uint8_t schema[32] = KB2_PCI_FUNCTION_SCHEMA_SHA256_BYTES;
    for (size_t i = 0; i < kb2_resource_grant_slot_count(grant); ++i) {
        kb2_resource_grant_slot_t slot;
        if (kb2_resource_grant_slot(grant, i, &slot) != KB2_PROTOCOL_OK) return -EINVAL;
        if (slot.slot_id != authority->slot_id) continue;
        if (slot.resource_type != KB2_CLOSURE_RESOURCE_DEVICE ||
            memcmp(slot.interface_schema_digest, schema, sizeof(schema)) ||
            slot.state != KB2_RESOURCE_GRANT_SLOT_PRESENT) return -EACCES;
        for (size_t j = 0; j < slot.object_count; ++j) {
            kb2_resource_grant_object_t object;
            if (kb2_resource_grant_object(grant, slot.object_start + j, &object) != KB2_PROTOCOL_OK)
                return -EINVAL;
            if (object.object_id != authority->object_id) continue;
            if (object.slot_id != authority->slot_id ||
                object.granted_rights != KB2_PCI_FUNCTION_REQUIRED_RIGHTS || object.handle_count != 1)
                return -EACCES;
            kb2_resource_grant_handle_binding_t binding;
            if (kb2_resource_grant_handle_binding(grant, object.handle_start, &binding) != KB2_PROTOCOL_OK)
                return -EINVAL;
            if (binding.object_id != authority->object_id ||
                binding.role != KB2_PCI_FUNCTION_NATIVE_HANDLE_ROLE_DEVICE) return -EACCES;
            *index = binding.transfer_handle_index;
            return 0;
        }
        return -EACCES;
    }
    return -ENOENT;
}

int ph_device_grant_take(struct ph_device_grant *out, struct ph_bootstrap_receiver *bundle,
    const struct ph_package *package, const struct ph_device_authority *authority) {
    if (!out || !bundle || !package || !authority || !authority->generation ||
        !authority->object_id || !authority->slot_id || !authority->node_id)
        return -EINVAL;
    if (out->owned) return -EBUSY;
    if (out->generation >= authority->generation || bundle->generation != authority->generation ||
        package->common.grant.generation != authority->generation) return -ESTALE;
    if (!package->common.operations || !bundle->complete || bundle->failed ||
        !bundle->artifact_count || bundle->artifact_count > PH_BOOTSTRAP_MAX_ARTIFACTS ||
        bundle->artifact_count != package->common.artifact_count ||
        bundle->resource_count > PH_BOOTSTRAP_MAX_RESOURCES ||
        bundle->received != 2 + bundle->artifact_count + bundle->resource_count) return -EINVAL;
    if (!visible(&package->common.manifest, authority)) return -EACCES;
    uint32_t index;
    int result = select_handle(&package->common.grant, authority, &index);
    if (result) return result;
    if (index >= bundle->resource_count) return -EINVAL;
    struct ph_bootstrap_item *item = &bundle->items[2 + bundle->artifact_count + index];
    uint64_t fd = item->capability.fd;
    if (fd > INT32_MAX || item->size || item->capability.rights != PH_DEVICE_FUNCTION_RIGHTS)
        return -EACCES;
    struct pacha_fd_info info;
    if (pacha_invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, fd, NULL, 0, &info, sizeof info))
        return -EBADF;
    if (info.type != PACHA_DEVICE || info.rights != PH_DEVICE_FUNCTION_RIGHTS) return -EACCES;
    uint64_t selector = PACHA_DMA_INFO;
    struct pacha_resource window;
    if (pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, fd, &selector, sizeof selector,
                     &window, sizeof window) || window.id != authority->native_device ||
        window.kind != PACHA_DMA_WINDOW || !window.bytes) return -ENODEV;
    *out = (struct ph_device_grant){
        .generation = authority->generation, .object_id = authority->object_id,
        .native_device = window.id, .fd = fd, .owned = 1,
    };
    item->capability.fd = PH_IPC_NO_FD;
    return 0;
}

int ph_device_grant_close(struct ph_device_grant *grant, uint64_t generation)
{
    if (!grant || !generation) return -EINVAL;
    if (grant->generation != generation) return -ESTALE;
    if (!grant->owned) return 0;
    if (pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, grant->fd, NULL, 0, NULL, 0)) return -EBADF;
    grant->owned = 0;
    grant->fd = -1;
    return 0;
}
