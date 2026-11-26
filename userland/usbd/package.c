/* SPDX-License-Identifier: MIT */
#include "package.h"
#include "../kobox2_owner/boot.h"
#include <usbd/boot_config.h>

#include <filed_client/module_image.h>
#include <kobox2/closure.h>
#include <kobox2/pci_function_layout.h>
#include <kobox2/acpi_power_layout.h>
#include <kobox2/platform_device_layout.h>
#include <kobox2/resource_grant.h>
#include <kobox2/sha256.h>
#include <pacha/capsule.h>
#include <pacha/ipc.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* The generated closure is authoritative. xHCI shares one owner for HID and
 * mass storage; NVMe uses its own PCI capability and package generation. */
static const char *package_root(uint32_t kind) {
    if (kind == USBD_KIND_USB_XHCI) return "/srv/kobox2/usb-storage";
    if (kind == USBD_KIND_NVME) return "/srv/kobox2/nvme";
    if (kind == USBD_KIND_PS2) return "/srv/kobox2/ps2";
    return NULL;
}

/* Owner-side package selection, independent of USB startup messages. */
enum { PACKAGE_ACPI_POWER = 0x100 };
static int is_platform(const struct usbd_package *package) {
    return package->kind == USBD_KIND_PS2 || package->kind == PACKAGE_ACPI_POWER;
}
static const uint8_t power_schema[32] = KB2_ACPI_POWER_SCHEMA_SHA256_BYTES;
static const uint8_t device_schema[32] = KB2_PCI_FUNCTION_SCHEMA_SHA256_BYTES;
static const uint8_t platform_schema[32] = KB2_PLATFORM_DEVICE_SCHEMA_SHA256_BYTES;
static const uint8_t *package_schema(const struct usbd_package *package) {
    if (package->kind == PACKAGE_ACPI_POWER) return power_schema;
    return package->kind == USBD_KIND_PS2 ? platform_schema : device_schema;
}
static uint64_t package_native_rights(const struct usbd_package *package) {
    return is_platform(package) ? PH_PLATFORM_CONTROLLER_RIGHTS : PH_DEVICE_FUNCTION_RIGHTS;
}

static int make_blob(const void *bytes, size_t size, struct ph_bootstrap_item *item) {
    if (!bytes || !size || size > UINT64_MAX - 4095)
        return -22;
    uint64_t mapped = (size + 4095) & ~UINT64_C(4095);
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE;
    pacha_fd_t fd = pacha_vmo_create(mapped, rights, 0);
    if (fd < 16)
        return fd < 0 ? fd : -12;
    void *view = pacha_mmap(fd, mapped,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (!view) {
        (void)pacha_fd_close(fd);
        return -5;
    }
    memcpy(view, bytes, size);
    if (size < mapped)
        memset((unsigned char *)view + size, 0, mapped - size);
    int error = pacha_munmap(view, mapped);
    if (error) {
        (void)pacha_fd_close(fd);
        return error;
    }
    *item = (struct ph_bootstrap_item){.size = size,
        .capability = {.fd = (uint64_t)fd, .rights = PH_BOOTSTRAP_BLOB_RIGHTS,
            .flags = PACHA_FD_FLAG_CLOEXEC}};
    return 0;
}

static int load_blob(pacha_fd_t filed_fd, const char *path, const char *name,
    struct ph_bootstrap_item *item, uint8_t digest[32]) {
    struct filed_client_module_image image = {0};
    int error = filed_client_load_module_image(filed_fd, path, name, &image);
    if (!error) {
        kb2_sha256(image.data, image.size, digest);
        error = make_blob(image.data, image.size, item);
    }
    filed_client_release_module_image(&image);
    return error;
}

static int load_manifest(pacha_fd_t filed_fd, struct usbd_package *package,
    const char *root) {
    struct filed_client_module_image image = {0};
    char path[160];
    if (snprintf(path, sizeof(path), "%s/manifest.bin", root) >= (int)sizeof(path))
        return -7;
    int error = filed_client_load_module_image(filed_fd,
        path, "block-manifest", &image);
    if (error) return error;
    if (!image.size || image.size > sizeof(package->manifest)) {
        filed_client_release_module_image(&image);
        return -7;
    }
    memcpy(package->manifest, image.data, image.size);
    package->manifest_size = image.size;
    filed_client_release_module_image(&image);
    if (kb2_closure_manifest_decode(package->manifest, package->manifest_size,
            &package->decoded) != KB2_PROTOCOL_OK) return -22;
    package->artifact_count = kb2_closure_manifest_artifact_count(&package->decoded);
    if (package->artifact_count < 2 ||
        package->artifact_count > USBD_PACKAGE_MAX_ARTIFACTS ||
        kb2_closure_manifest_resource_count(&package->decoded) != (package->i2c_fd ? 2u : 1u) ||
        kb2_closure_manifest_binding_count(&package->decoded) != package->artifact_count * (package->i2c_fd ? 2u : 1u))
        return -22;
    for (size_t i = 0; i < kb2_closure_manifest_resource_count(&package->decoded); ++i) {
        kb2_closure_manifest_resource_t resource;
        if (kb2_closure_manifest_resource(&package->decoded, i, &resource) != KB2_PROTOCOL_OK ||
            resource.slot_id != i + 1 || resource.type != KB2_CLOSURE_RESOURCE_DEVICE ||
            resource.minimum_count != 1 || resource.maximum_count != 1 ||
            resource.required_rights != KB2_PCI_FUNCTION_REQUIRED_RIGHTS ||
            resource.maximum_rights != KB2_PCI_FUNCTION_REQUIRED_RIGHTS ||
            resource.flags != (KB2_CLOSURE_RESOURCE_FLAG_REQUIRED |
                               KB2_CLOSURE_RESOURCE_FLAG_SHARED) ||
            memcmp(resource.interface_schema_digest, i ? device_schema : package_schema(package), 32))
            return -22;
    }
    return 0;
}

static int safe_module_name(kb2_closure_string_t name) {
    if (!name.data || !name.length || name.length > 63) return 0;
    for (uint32_t i = 0; i < name.length; ++i) {
        const char c = name.data[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

int usbd_package_open(struct usbd_package *package, pacha_fd_t filed_fd, pacha_fd_t device_fd,
    uint32_t kind) {
    if (!package || package->device_fd) return -22;
    package->kind = kind;
    return usbd_package_open_root(package, filed_fd, device_fd, package_root(kind));
}

int usbd_package_open_power(struct usbd_package *package, pacha_fd_t filed_fd, pacha_fd_t device_fd) {
    if (!package || package->device_fd) return -22;
    package->kind = PACKAGE_ACPI_POWER;
    return usbd_package_open_root(package, filed_fd, device_fd, "/srv/kobox2/acpi-power");
}

int usbd_package_open_touchpad(struct usbd_package *package, pacha_fd_t filed,
    pacha_fd_t ec, pacha_fd_t i2c)
{
    if (!package || package->device_fd || i2c < 16) return -EINVAL;
    struct pacha_capsule_info info = {0};
    int error = pacha_capsule_query(i2c, &info);
    if (error) return error;
    const uint64_t rights = PH_DEVICE_FUNCTION_RIGHTS | PACHA_FD_RIGHT_TRANSFER;
    if (info.kind != PACHA_CAPSULE_KIND_DEVICE || !info.device ||
        (info.rights & rights) != rights || !(info.flags & PACHA_CAPSULE_DMA_TRANSLATED) ||
        (info.flags & PACHA_CAPSULE_DMA_QUARANTINED)) return -EACCES;
    package->kind = PACKAGE_ACPI_POWER;
    package->i2c_fd = i2c;
    package->device = (struct ph_device_authority){
        .object_id = 2, .native_device = info.device, .slot_id = 2, .node_id = 1};
    return usbd_package_open_root(package, filed, ec, "/srv/kobox2/i2c-touchpad");
}

int usbd_package_open_root(struct usbd_package *package, pacha_fd_t filed_fd,
    pacha_fd_t device_fd, const char *root) {
    if (!package || !root || package->device_fd || filed_fd < 16 || device_fd < 16)
        return -22;
    struct pacha_capsule_info info = {0};
    int error = pacha_capsule_query(device_fd, &info);
    const int platform = is_platform(package);
    const uint64_t device_rights = package_native_rights(package) | PACHA_FD_RIGHT_TRANSFER;
    if (error || info.kind != (platform ? PACHA_CAPSULE_KIND_PLATFORM_DEVICE : PACHA_CAPSULE_KIND_DEVICE) ||
        (package->kind == PACKAGE_ACPI_POWER && (info.index != PACHA_PLATFORM_DEVICE_ACPI_EC ||
            !(info.flags & PACHA_PLATFORM_ECDT))) ||
        (info.rights & device_rights) != device_rights || !info.device ||
        (!platform && (!(info.flags & PACHA_CAPSULE_DMA_TRANSLATED) ||
        (info.flags & PACHA_CAPSULE_DMA_QUARANTINED))))
        return error ? error : -13;
    package->device_fd = device_fd;
    if (platform)
        package->platform = (struct ph_platform_authority){
            .object_id = 1, .platform_id = info.device, .slot_id = 1, .node_id = 1};
    else
        package->device = (struct ph_device_authority){
            .object_id = 1, .native_device = info.device, .slot_id = 1, .node_id = 1};
    struct filed_client_module_image sandbox = {0};
    error = load_manifest(filed_fd, package, root);
    if (error) goto fail;
    char sandbox_path[160];
    if (snprintf(sandbox_path, sizeof(sandbox_path), "%s/sandbox.elf", root) >=
        (int)sizeof(sandbox_path)) { error = -7; goto fail; }
    error = filed_client_load_module_image(filed_fd,
        sandbox_path, "block-sandbox", &sandbox);
    if (error)
        goto fail;
    package->sandbox = sandbox.data;
    package->sandbox_size = sandbox.size;
    package->sandbox_storage = sandbox.data;
    for (size_t i = 0; i < package->artifact_count; ++i) {
        kb2_closure_manifest_artifact_t artifact;
        if (kb2_closure_manifest_artifact(&package->decoded, i, &artifact) != KB2_PROTOCOL_OK ||
            artifact.node_id != i + 1 || !safe_module_name(artifact.namespace_name) ||
            artifact.kind != (i ? KB2_CLOSURE_ARTIFACT_RELOCATABLE_MODULE :
                KB2_CLOSURE_ARTIFACT_SHARED_PROVIDER) ||
            !(artifact.flags & KB2_CLOSURE_ARTIFACT_FLAG_NATIVE_LINUX)) {
            error = -22; goto fail;
        }
        if (!i && (artifact.namespace_name.length != 4 ||
                   memcmp(artifact.namespace_name.data, "core", 4))) {
            error = -22; goto fail;
        }
        char path[160], name[64];
        memcpy(name, artifact.namespace_name.data, artifact.namespace_name.length);
        name[artifact.namespace_name.length] = 0;
        int written = i ? snprintf(path, sizeof(path), "%s/modules/%s.ko",
            root, name) : snprintf(path, sizeof(path), "%s/core.so", root);
        if (written < 0 || (size_t)written >= sizeof(path)) { error = -7; goto fail; }
        uint8_t digest[32];
        error = load_blob(filed_fd, path, name, &package->items[i + 2], digest);
        if (error) goto fail;
        if (package->items[i + 2].size != artifact.content_size ||
            memcmp(digest, artifact.content_digest, sizeof(digest))) {
            error = -74; goto fail;
        }
    }
    kb2_sha256(package->manifest, package->manifest_size, package->identity.manifest_digest);
    error = make_blob(package->manifest, package->manifest_size, &package->items[0]);
    if (!error)
        return 0;
fail:
    (void)usbd_package_close(package);
    return error;
}

int usbd_package_bind(struct usbd_package *package, uint64_t generation) {
    if (!package || !package->device_fd || !package->manifest_size || !generation ||
        package->items[1].capability.fd)
        return -22;
    package->identity.generation = generation;
    package->device.generation = generation;
    package->platform.generation = generation;
    const unsigned count = package->i2c_fd ? 2 : 1;
    kb2_resource_grant_slot_source_t slots[2] = {0};
    kb2_resource_grant_object_source_t objects[2] = {0};
    kb2_resource_grant_handle_binding_t handles[2] = {0};
    for (unsigned i = 0; i < count; ++i) {
        slots[i] = (kb2_resource_grant_slot_source_t){.slot_id = i + 1,
            .resource_type = KB2_CLOSURE_RESOURCE_DEVICE, .state = KB2_RESOURCE_GRANT_SLOT_PRESENT};
        memcpy(slots[i].interface_schema_digest, i ? device_schema : package_schema(package), 32);
        objects[i] = (kb2_resource_grant_object_source_t){.slot_id = i + 1, .object_id = i + 1,
            .granted_rights = KB2_PCI_FUNCTION_REQUIRED_RIGHTS};
        handles[i] = (kb2_resource_grant_handle_binding_t){.object_id = i + 1,
            .role = KB2_PCI_FUNCTION_NATIVE_HANDLE_ROLE_DEVICE, .transfer_handle_index = i};
    }
    kb2_resource_grant_source_t source = {.generation = generation, .slots = slots,
        .slot_count = count, .objects = objects, .object_count = count,
        .handle_bindings = handles, .handle_binding_count = count};
    memcpy(source.closure_manifest_digest, package->identity.manifest_digest, 32);
    if (kb2_resource_grant_encode(package->grant, sizeof(package->grant),
            &package->grant_size, &source) != KB2_PROTOCOL_OK)
        return -22;
    kb2_sha256(package->grant, package->grant_size, package->identity.grant_digest);
    int error = make_blob(package->grant, package->grant_size, &package->items[1]);
    if (error)
        return error;
    package->items[package->artifact_count + 2] = (struct ph_bootstrap_item){
        .capability = {.fd = (uint64_t)package->device_fd,
            .rights = package_native_rights(package), .flags = PACHA_FD_FLAG_CLOEXEC}};
    if (package->i2c_fd)
        package->items[package->artifact_count + 3] = (struct ph_bootstrap_item){
            .capability = {.fd = (uint64_t)package->i2c_fd, .rights = PH_DEVICE_FUNCTION_RIGHTS,
                .flags = PACHA_FD_FLAG_CLOEXEC}};
    return 0;
}

int usbd_package_unbind(struct usbd_package *package, uint64_t generation) {
    if (!package || !generation || package->identity.generation != generation ||
        package->device.generation != generation)
        return -22;
    uint64_t fd = package->items[1].capability.fd;
    if (fd >= 16) {
        int error = pacha_fd_close((pacha_fd_t)fd);
        if (error)
            return error;
        package->items[1] = (struct ph_bootstrap_item){0};
    }
    package->identity.generation = 0;
    package->device.generation = 0;
    package->platform.generation = 0;
    package->grant_size = 0;
    memset(package->identity.grant_digest, 0, sizeof(package->identity.grant_digest));
    return 0;
}

static void *package_allocate(void *context, size_t size) {
    (void)context;
    return malloc(size);
}

static void package_deallocate(void *context, void *pointer, size_t size) {
    (void)context;
    (void)size;
    free(pointer);
}

int usbd_package_configure_controller(
    const struct usbd_package *package, kb2_controller_t *controller) {
    if (!package || !controller || !package->manifest_size)
        return -22;
    kb2_closure_builder_t *builder = NULL;
    kb2_closure_t *closure = NULL;
    kb2_status_t status = kb2_closure_builder_create(
        package_allocate, package_deallocate, NULL,
        package->identity.manifest_digest, 32, &builder);
    if (status != KB2_STATUS_OK)
        return -12;
    for (size_t i = 0; i < package->artifact_count && status == KB2_STATUS_OK; ++i) {
        kb2_closure_manifest_artifact_t artifact;
        if (kb2_closure_manifest_artifact(&package->decoded, i, &artifact) != KB2_PROTOCOL_OK) {
            status = KB2_STATUS_INVALID_ARGUMENT; break;
        }
        status = kb2_closure_builder_add_artifact(builder, artifact.node_id,
            i ? KB2_ARTIFACT_RELOCATABLE_MODULE : KB2_ARTIFACT_SHARED_PROVIDER,
            artifact.content_digest, 32, artifact.namespace_name.data,
            artifact.namespace_name.length);
        if (status == KB2_STATUS_OK)
            status = kb2_closure_builder_set_native_lifecycle(builder, artifact.node_id);
        if (status == KB2_STATUS_OK &&
            (artifact.flags & KB2_CLOSURE_ARTIFACT_FLAG_ROOT))
            status = kb2_closure_builder_mark_root(builder, artifact.node_id);
    }
    for (size_t i = 0; i < kb2_closure_manifest_dependency_count(&package->decoded) &&
            status == KB2_STATUS_OK; ++i)
    {
        kb2_closure_manifest_dependency_t edge;
        if (kb2_closure_manifest_dependency(&package->decoded, i, &edge) != KB2_PROTOCOL_OK) {
            status = KB2_STATUS_INVALID_ARGUMENT; break;
        }
        status = kb2_closure_builder_add_dependency(builder,
            edge.consumer_node_id, edge.provider_node_id);
    }
    size_t resources = kb2_closure_manifest_resource_count(&package->decoded);
    for (size_t i = 0; i < resources && status == KB2_STATUS_OK; ++i)
        status = kb2_closure_builder_add_resource(builder, i + 1, KB2_RESOURCE_DEVICE,
            i ? device_schema : package_schema(package), 32, 1, 1,
            KB2_PCI_FUNCTION_REQUIRED_RIGHTS, KB2_PCI_FUNCTION_REQUIRED_RIGHTS,
            KB2_RESOURCE_REQUIRED | KB2_RESOURCE_SHARED);
    for (size_t i = 0; i < resources * package->artifact_count && status == KB2_STATUS_OK; ++i) {
        kb2_closure_manifest_binding_t binding;
        if (kb2_closure_manifest_binding(&package->decoded, i, &binding) != KB2_PROTOCOL_OK ||
            binding.slot_id != i / package->artifact_count + 1 ||
            binding.node_id != i % package->artifact_count + 1) {
            status = KB2_STATUS_INVALID_ARGUMENT; break;
        }
        status = kb2_closure_builder_bind_resource(builder, binding.slot_id, binding.node_id);
    }
    if (status == KB2_STATUS_OK)
        status = kb2_closure_builder_seal(builder, &closure);
    if (status == KB2_STATUS_OK)
        status = kb2_controller_set_closure(controller, closure);
    kb2_closure_destroy(closure);
    kb2_closure_builder_destroy(builder);
    if (status != KB2_STATUS_OK)
        return -22;
    uint8_t capability_digest[32], channel_digest[32];
    static const char channel_contract[] = PH_OWNER_CHANNEL_CONTRACT;
    uint8_t schemas[64];
    memcpy(schemas, package_schema(package), 32);
    if (package->i2c_fd) memcpy(schemas + 32, device_schema, 32);
    kb2_sha256(schemas, resources * 32, capability_digest);
    kb2_sha256(channel_contract, sizeof(channel_contract) - 1, channel_digest);
    const uint8_t *const digests[] = {
        package->identity.manifest_digest, capability_digest, channel_digest,
    };
    const uint64_t limits[] = {256u << 20, 1, 2, 64};
    for (unsigned kind = KB2_DIGEST_PROFILE; kind <= KB2_DIGEST_CHANNEL_SET; ++kind)
        if (kb2_controller_set_digest(controller, kind,
                digests[kind - KB2_DIGEST_PROFILE], 32) != KB2_STATUS_OK)
            return -22;
    for (unsigned kind = 0; kind <= KB2_LIMIT_OUTSTANDING_REQUEST_COUNT; ++kind)
        if (kb2_controller_set_limit(controller, kind, limits[kind]) != KB2_STATUS_OK)
            return -22;
    return 0;
}

int usbd_package_close(struct usbd_package *package) {
    if (!package)
        return -22;
    int first = 0;
    for (size_t i = 0; i < package->artifact_count + 2; ++i) {
        uint64_t fd = package->items[i].capability.fd;
        if (fd >= 16) {
            int error = pacha_fd_close((pacha_fd_t)fd);
            if (error && !first)
                first = error;
            if (!error)
                package->items[i].capability.fd = 0;
        }
    }
    if (!first) {
        free(package->sandbox_storage);
        memset(package, 0, sizeof(*package));
    }
    return first;
}
