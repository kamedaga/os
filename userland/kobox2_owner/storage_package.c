/* SPDX-License-Identifier: MIT */
#include "storage_package.h"
#include "../kobox2_adapter/device_authority.h"
#include "../../abi/include/pacha/invoke.h"
#include "../../musl/pachaos/include/pachaos/start.h"
#include <kobox2/pci_function_layout.h>
#include <kobox2/resource_grant.h>
#include <kobox2/sha256.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t device_schema[32] = KB2_PCI_FUNCTION_SCHEMA_SHA256_BYTES;

static int close_item(struct ph_bootstrap_item *item)
{
    if (item->capability.fd == PH_IPC_NO_FD) return 0;
    if (pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, item->capability.fd, NULL, 0, NULL, 0))
        return -EBADF;
    item->capability.fd = PH_IPC_NO_FD;
    return 0;
}

static int make_blob(const void *bytes, size_t size, struct ph_bootstrap_item *item)
{
    if (!bytes || !size || size > SIZE_MAX - 4095) return -EINVAL;
    const size_t mapped = (size + 4095) & ~(size_t)4095;
    struct pacha_alloc alloc = {
        .create = {PACHA_NO_FD, 0, PH_BOOTSTRAP_BLOB_RIGHTS | PACHA_R_TRANSFER | PACHA_R_WRITE},
        .amount = mapped,
    };
    int fd = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, PACHA_NO_FD,
                          &alloc, sizeof alloc, NULL, 0);
    if (fd < 0) return fd == PACHA_NO_MEMORY ? -ENOMEM : -EIO;
    /* 確保直後から所有者を記録する。相手には読取りと検査だけを委譲する。 */
    *item = (struct ph_bootstrap_item){.size = size, .capability = {fd, PH_BOOTSTRAP_BLOB_RIGHTS}};
    const unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {.address = 0x60000000, .bytes = mapped, .source = fd,
        .placement = PACHA_HINT, .protection = rw, .ceiling = rw};
    struct pacha_list list = {(uintptr_t)&map, 1};
    uint64_t address;
    if (pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, PACHA_LIBC_SELF,
                     &list, sizeof list, &address, sizeof address)) return -ENOMEM;
    memcpy((void *)address, bytes, size);
    struct pacha_range range = {address, mapped};
    if (pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, PACHA_LIBC_SELF,
                     &range, sizeof range, NULL, 0)) return -EIO;
    return 0;
}

int ph_storage_package_open(struct ph_storage_package *owner, const struct ph_bootfs *archive,
                            int ram_root)
{
    const char *root = ram_root ? "/srv/kobox2/ramfs" : "/srv/kobox2/storage";
    return ph_package_open_at(owner, archive, root, ram_root);
}

/* 装置と一緒に起動する Linux コアの検査と転送は全 PCI サービスで共通。 */
int ph_package_open_at(struct ph_storage_package *owner, const struct ph_bootfs *archive,
                       const char *root, int ram_root)
{
    if (!owner || !archive || owner->items || !root || strlen(root) > 70) return -EINVAL;
    owner->ram_root = ram_root;
    char path[96];
    snprintf(path, sizeof(path), "%s/sandbox.elf", root);
    int error = ph_bootfs_find(archive, path, &owner->sandbox, &owner->sandbox_size);
    snprintf(path, sizeof(path), "%s/manifest.bin", root);
    if (!error) error = ph_bootfs_find(archive,
        path, &owner->manifest, &owner->manifest_size);
    if (error) return error;
    if (!owner->sandbox_size || kb2_closure_manifest_decode(owner->manifest,
            owner->manifest_size, &owner->decoded)) return -EBADMSG;
    owner->artifact_count = kb2_closure_manifest_artifact_count(&owner->decoded);
    if (!owner->artifact_count || owner->artifact_count > PH_BOOTSTRAP_MAX_ARTIFACTS ||
        kb2_closure_manifest_resource_count(&owner->decoded) != (owner->ram_root ? 0u : 1u) ||
        (owner->ram_root && kb2_closure_manifest_binding_count(&owner->decoded))) return -EBADMSG;
    kb2_closure_manifest_resource_t resource;
    if (!owner->ram_root && (kb2_closure_manifest_resource(&owner->decoded, 0, &resource) ||
        resource.slot_id != 1 || resource.type != KB2_CLOSURE_RESOURCE_DEVICE ||
        resource.minimum_count != 1 || resource.maximum_count != 1 ||
        resource.required_rights != KB2_PCI_FUNCTION_REQUIRED_RIGHTS ||
        resource.maximum_rights != KB2_PCI_FUNCTION_REQUIRED_RIGHTS ||
        resource.flags != (KB2_CLOSURE_RESOURCE_FLAG_REQUIRED | KB2_CLOSURE_RESOURCE_FLAG_SHARED) ||
        memcmp(resource.interface_schema_digest, device_schema, 32))) return -EBADMSG;
    if (!ram_root && owner->root_type) {
        error = ph_storage_select(owner, owner->root_type);
        if (error) return error;
    }
    /* 成果物、マニフェスト、委譲記録と、起動時の端点対・Task・Thread・書込み窓。 */
    error = ph_reserve_fds(owner->artifact_count + 7);
    if (error) return error;
    owner->items = calloc(owner->artifact_count + 3, sizeof(*owner->items));
    if (!owner->items) return -ENOMEM;
    for (size_t i = 0; i < owner->artifact_count + 3; ++i)
        owner->items[i].capability.fd = PH_IPC_NO_FD;
    for (size_t i = 0; i < owner->artifact_count; ++i) {
        kb2_closure_manifest_artifact_t artifact;
        if (kb2_closure_manifest_artifact(&owner->decoded, i, &artifact) ||
            artifact.node_id != i + 1 || !artifact.namespace_name.length) return -EBADMSG;
        kb2_closure_string_t name = artifact.namespace_name;
        for (uint32_t j = 0; j < name.length; ++j) {
            unsigned char c = (unsigned char)name.data[j];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-')) return -EBADMSG;
        }
        if (!i && (name.length != 4 || memcmp(name.data, "core", 4))) return -EBADMSG;
        size_t path_size = (size_t)name.length + strlen(root) + sizeof("/modules/.ko");
        char *path = malloc(path_size);
        if (!path) return -ENOMEM;
        if (i) snprintf(path, path_size, "%s/modules/%.*s.ko",
            root, (int)name.length, name.data);
        else snprintf(path, path_size, "%s/core.so", root);
        const unsigned char *bytes;
        size_t size;
        error = ph_bootfs_find(archive, path, &bytes, &size);
        free(path);
        uint8_t digest[32];
        if (error) return error;
        kb2_sha256(bytes, size, digest);
        if (size != artifact.content_size || memcmp(digest, artifact.content_digest, 32))
            return -EBADMSG;
        error = make_blob(bytes, size, &owner->items[i + 2]);
        if (error) return error;
    }
    kb2_sha256(owner->manifest, owner->manifest_size, owner->identity.manifest_digest);
    return make_blob(owner->manifest, owner->manifest_size, &owner->items[0]);
}

int ph_storage_grant(struct ph_storage_package *owner, uint64_t generation, int device_fd)
{
    if (!owner || !owner->items || !generation || (!owner->ram_root && device_fd < 0))
        return -EINVAL;
    if (owner->items[1].capability.fd != PH_IPC_NO_FD) return -EBUSY;
    owner->identity.generation = generation;
    kb2_resource_grant_slot_source_t slot = {.slot_id = 1,
        .resource_type = KB2_CLOSURE_RESOURCE_DEVICE, .state = KB2_RESOURCE_GRANT_SLOT_PRESENT};
    memcpy(slot.interface_schema_digest, device_schema, 32);
    kb2_resource_grant_object_source_t object = {.slot_id = 1, .object_id = 1,
        .granted_rights = KB2_PCI_FUNCTION_REQUIRED_RIGHTS};
    kb2_resource_grant_handle_binding_t handle = {.object_id = 1,
        .role = KB2_PCI_FUNCTION_NATIVE_HANDLE_ROLE_DEVICE, .transfer_handle_index = 0};
    kb2_resource_grant_source_t source = {.generation = generation, .slots = &slot, .slot_count = 1,
        .objects = &object, .object_count = 1, .handle_bindings = &handle, .handle_binding_count = 1};
    if (owner->ram_root) {
        source.slots = NULL; source.slot_count = 0;
        source.objects = NULL; source.object_count = 0;
        source.handle_bindings = NULL; source.handle_binding_count = 0;
    }
    memcpy(source.closure_manifest_digest, owner->identity.manifest_digest, 32);
    size_t capacity, used;
    if (kb2_resource_grant_encoded_size(&source, &capacity)) return -EINVAL;
    uint8_t *grant = malloc(capacity);
    if (!grant) return -ENOMEM;
    int error = kb2_resource_grant_encode(grant, capacity, &used, &source) ? -EINVAL : 0;
    if (!error) {
        kb2_sha256(grant, used, owner->identity.grant_digest);
        error = make_blob(grant, used, &owner->items[1]);
    }
    free(grant);
    if (error) return error;
    if (!owner->ram_root) owner->items[owner->artifact_count + 2] = (struct ph_bootstrap_item){
        .capability = {.fd = device_fd, .rights = PH_DEVICE_FUNCTION_RIGHTS}};
    return 0;
}

int ph_storage_unbind(struct ph_storage_package *owner)
{
    if (!owner || !owner->items) return -EINVAL;
    return close_item(&owner->items[1]);
}

int ph_storage_package_close(struct ph_storage_package *owner)
{
    if (!owner) return -EINVAL;
    /* 最後の装置FDは借用しているため、成果物までを閉じる。 */
    int error = 0;
    for (size_t i = 0; owner->items && i < owner->artifact_count + 2; ++i) {
        int rc = close_item(&owner->items[i]);
        if (!error) error = rc;
    }
    if (error) return error;
    free(owner->items);
    free(owner->selection);
    *owner = (struct ph_storage_package){0};
    return 0;
}
