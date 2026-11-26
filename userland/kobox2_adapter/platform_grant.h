/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_PLATFORM_GRANT_H
#define PACHA_KOBOX_PLATFORM_GRANT_H
#include "platform_authority.h"
#include "package.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <string.h>

static inline int ph_platform_grant_take(struct ph_bootstrap_receiver *bundle,
    const struct ph_package *package, const struct ph_platform_authority *authority, const uint8_t schema[32],
    uint64_t required_rights, uint64_t handle_role, uint64_t kind, uint64_t evidence_flag,
    pacha_fd_t *out)
{
    if (!bundle || !package || !authority || !out || *out >= 16 ||
        !bundle->complete || bundle->failed || !bundle->resource_count || bundle->resource_count > PH_BOOTSTRAP_MAX_RESOURCES ||
        authority->generation != bundle->generation || !authority->generation ||
        !authority->platform_id || authority->object_id != 1 ||
        authority->slot_id != 1 || authority->node_id != 1 ||
        package->common.grant.generation != authority->generation ||
        kb2_resource_grant_slot_count(&package->common.grant) != bundle->resource_count)
        return -EINVAL;
    kb2_closure_manifest_resource_t resource;
    kb2_resource_grant_slot_t slot;
    kb2_resource_grant_object_t object;
    kb2_resource_grant_handle_binding_t binding;
    if (kb2_closure_manifest_resource_count(&package->common.manifest) != bundle->resource_count ||
        kb2_closure_manifest_resource(&package->common.manifest, 0, &resource) ||
        resource.slot_id != 1 || resource.type != KB2_CLOSURE_RESOURCE_DEVICE ||
        resource.minimum_count != 1 || resource.maximum_count != 1 ||
        resource.required_rights != required_rights ||
        resource.maximum_rights != required_rights ||
        memcmp(resource.interface_schema_digest, schema, 32) ||
        kb2_resource_grant_slot(&package->common.grant, 0, &slot) ||
        slot.slot_id != 1 || slot.object_count != 1 ||
        slot.resource_type != KB2_CLOSURE_RESOURCE_DEVICE || slot.state != KB2_RESOURCE_GRANT_SLOT_PRESENT ||
        memcmp(slot.interface_schema_digest, schema, 32) ||
        kb2_resource_grant_object(&package->common.grant, slot.object_start, &object) ||
        object.object_id != 1 || object.slot_id != 1 || object.handle_count != 1 ||
        object.granted_rights != required_rights ||
        kb2_resource_grant_handle_binding(&package->common.grant, object.handle_start, &binding) ||
        binding.object_id != 1 || binding.role != handle_role ||
        binding.transfer_handle_index != 0)
        return -EACCES;
    int visible = 0;
    for (size_t i = 0; i < kb2_closure_manifest_binding_count(&package->common.manifest); i++) {
        kb2_closure_manifest_binding_t binding;
        if (kb2_closure_manifest_binding(&package->common.manifest, i, &binding)) return -EINVAL;
        if (binding.slot_id == authority->slot_id && binding.node_id == authority->node_id) visible = 1;
    }
    if (!visible) return -EACCES;
    struct ph_bootstrap_item *item = &bundle->items[2 + bundle->artifact_count];
    if (item->size || item->capability.rights != PH_PLATFORM_CONTROLLER_RIGHTS ||
        item->capability.flags != PACHA_FD_FLAG_CLOEXEC || item->capability.transfer_flags)
        return -EACCES;
    struct pacha_fd_info fd_info;
    if (pacha_syscall2(PACHA_FD_SYSCALL_GET_INFO, item->capability.fd, (uintptr_t)&fd_info) ||
        fd_info.kind != PACHA_FD_KIND_PLATFORM_DEVICE || fd_info.rights != PH_PLATFORM_CONTROLLER_RIGHTS ||
        fd_info.flags != PACHA_FD_FLAG_CLOEXEC)
        return -EACCES;
    struct pacha_capsule_info info = {0};
    int result = pacha_capsule_query((pacha_fd_t)item->capability.fd, &info);
    if (result || info.kind != PACHA_CAPSULE_KIND_PLATFORM_DEVICE ||
        info.device != authority->platform_id || info.index != kind ||
        !(info.flags & evidence_flag) || !(info.flags & PACHA_PLATFORM_CONTROLLER_WRITE) ||
        info.rights != PH_PLATFORM_CONTROLLER_RIGHTS)
        return result ? result : -EACCES;
    *out = (pacha_fd_t)item->capability.fd;
    item->capability.fd = PH_IPC_NO_FD;
    return 0;
}

#endif
