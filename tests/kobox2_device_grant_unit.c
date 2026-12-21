/* SPDX-License-Identifier: MIT */
/* Verified-package output and native syscall oracle, not hardware evidence. */
#include "kobox2_invoke.h"
#include "../userland/kobox2_adapter/device_grant.c"
#include <kobox2/pci_function_layout.h>
#include <kobox2/sha256.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static struct pacha_fd_info info;
static struct pacha_resource window;
static long info_result, query_result, close_result;
static unsigned int calls;
static struct ph_package package;
static struct ph_bootstrap_receiver bundle;
static struct ph_device_authority authority;
static uint8_t manifest_bytes[4096], grant_bytes[4096];

static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *in,
                        uint64_t size, void *out, uint64_t capacity)
{
    ++calls;
    assert(fd == 100 || fd == 101);
    if (group == PACHA_SYS_FD) {
        if (op == PACHA_FD_CLOSE) return close_result;
        assert(op == PACHA_FD_INSPECT && capacity == sizeof info);
        memcpy(out, &info, sizeof info);
        return info_result;
    }
    assert(group == PACHA_SYS_DEVICE && op == PACHA_DEVICE_INSPECT);
    assert(size == sizeof(uint64_t) && *(const uint64_t *)in == PACHA_DMA_INFO);
    assert(capacity == sizeof window);
    memcpy(out, &window, sizeof window);
    return query_result;
}

static void prepare_count(unsigned count) {
    static const struct kobox_package_operations operations = {0};
    static const uint8_t schema[32] = KB2_PCI_FUNCTION_SCHEMA_SHA256_BYTES;
    kb2_closure_manifest_artifact_t artifact = {.node_id = 1,
        .kind = KB2_CLOSURE_ARTIFACT_SHARED_PROVIDER,
        .flags = KB2_CLOSURE_ARTIFACT_FLAG_NATIVE_LINUX | KB2_CLOSURE_ARTIFACT_FLAG_ROOT,
        .content_size = 64, .namespace_name = {.data = "core", .length = 4}};
    memset(artifact.content_digest, 1, 32);
    kb2_closure_manifest_resource_t resource = {.slot_id = 1,
        .type = KB2_CLOSURE_RESOURCE_DEVICE, .minimum_count = 1, .maximum_count = count,
        .required_rights = KB2_PCI_FUNCTION_REQUIRED_RIGHTS,
        .maximum_rights = KB2_PCI_FUNCTION_REQUIRED_RIGHTS,
        .flags = KB2_CLOSURE_RESOURCE_FLAG_REQUIRED};
    memcpy(resource.interface_schema_digest, schema, 32);
    kb2_closure_manifest_binding_t binding = {.slot_id = 1, .node_id = 1};
    kb2_closure_manifest_source_t source = {.artifacts = &artifact, .artifact_count = 1,
        .resources = &resource, .resource_count = 1, .bindings = &binding, .binding_count = 1};
    size_t size;
    package = (struct ph_package){0};
    assert(kb2_closure_manifest_encode(manifest_bytes, sizeof(manifest_bytes), &size, &source) == KB2_PROTOCOL_OK);
    assert(kb2_closure_manifest_decode(manifest_bytes, size, &package.common.manifest) == KB2_PROTOCOL_OK);
    kb2_resource_grant_slot_source_t slot = {.slot_id = 1, .resource_type = KB2_CLOSURE_RESOURCE_DEVICE,
        .state = KB2_RESOURCE_GRANT_SLOT_PRESENT};
    memcpy(slot.interface_schema_digest, schema, 32);
    kb2_resource_grant_object_source_t objects[2] = {
        {.slot_id = 1, .object_id = 23, .granted_rights = KB2_PCI_FUNCTION_REQUIRED_RIGHTS},
        {.slot_id = 1, .object_id = 24, .granted_rights = KB2_PCI_FUNCTION_REQUIRED_RIGHTS}};
    kb2_resource_grant_handle_binding_t handles[2] = {
        {.object_id = 23, .role = KB2_PCI_FUNCTION_NATIVE_HANDLE_ROLE_DEVICE, .transfer_handle_index = 0},
        {.object_id = 24, .role = KB2_PCI_FUNCTION_NATIVE_HANDLE_ROLE_DEVICE, .transfer_handle_index = 1}};
    kb2_resource_grant_source_t grant = {.generation = 7, .slots = &slot, .slot_count = 1,
        .objects = objects, .object_count = count, .handle_bindings = handles, .handle_binding_count = count};
    kb2_sha256(manifest_bytes, size, grant.closure_manifest_digest);
    assert(kb2_resource_grant_encode(grant_bytes, sizeof(grant_bytes), &size, &grant) == KB2_PROTOCOL_OK);
    assert(kb2_resource_grant_decode(grant_bytes, size, &package.common.grant) == KB2_PROTOCOL_OK);
    assert(kb2_resource_grant_validate_manifest(&package.common.grant, &package.common.manifest) == KB2_PROTOCOL_OK);
    package.common.operations = &operations;
    package.common.artifact_count = 1;
    bundle = (struct ph_bootstrap_receiver){.generation = 7, .artifact_count = 1,
        .resource_count = count, .received = 3 + count, .complete = 1};
    bundle.items[3].capability = (struct ph_ipc_fd){.fd = 100,
        .rights = PH_DEVICE_FUNCTION_RIGHTS};
    if (count == 2) bundle.items[4].capability = (struct ph_ipc_fd){.fd = 101,
        .rights = PH_DEVICE_FUNCTION_RIGHTS};
    authority = (struct ph_device_authority){.generation = 7, .object_id = 23,
        .native_device = 42, .slot_id = 1, .node_id = 1};
    info = (struct pacha_fd_info){.type = PACHA_DEVICE, .rights = PH_DEVICE_FUNCTION_RIGHTS};
    window = (struct pacha_resource){.id = 42, .kind = PACHA_DMA_WINDOW, .bytes = 4096};
    info_result = close_result = query_result = 0;
    calls = 0;
}

static void prepare(void) { prepare_count(1); }

static void rejected(int error, unsigned int expected_calls) {
    struct ph_device_grant output = {0}, before = output;
    struct ph_bootstrap_receiver staged = bundle;
    assert(ph_device_grant_take(&output, &bundle, &package, &authority) == error);
    assert(!memcmp(&output, &before, sizeof(output)) && !memcmp(&bundle, &staged, sizeof(bundle)));
    assert(calls == expected_calls);
}

int main(void) {
    prepare(); authority.node_id = 2; rejected(-EACCES, 0);
    prepare(); authority.object_id = 24; rejected(-EACCES, 0);
    prepare(); authority.generation = 8; rejected(-ESTALE, 0);
    prepare(); bundle.complete = 0; rejected(-EINVAL, 0);
    prepare(); bundle.resource_count = 0; --bundle.received; rejected(-EINVAL, 0);
    prepare(); bundle.items[3].capability.fd = PH_IPC_NO_FD; rejected(-EACCES, 0);
    prepare(); bundle.items[3].capability.rights |= PACHA_R_TRANSFER; rejected(-EACCES, 0);
    prepare(); info.rights |= PACHA_R_TRANSFER; rejected(-EACCES, 1);
    prepare(); info.type = PACHA_MEMORY; rejected(-EACCES, 1);
    prepare(); info_result = PACHA_BAD_FD; rejected(-EBADF, 1);
    prepare(); window.id = 43; rejected(-ENODEV, 2);
    prepare(); window.kind = 0; rejected(-ENODEV, 2);
    prepare(); window.bytes = 0; rejected(-ENODEV, 2);
    prepare(); query_result = PACHA_DENIED; rejected(-ENODEV, 2);
    prepare();
    struct ph_device_grant output = {0};
    assert(!ph_device_grant_take(&output, &bundle, &package, &authority));
    assert(output.fd == 100 && output.object_id == 23 && output.native_device == 42 && output.generation == 7);
    assert(bundle.items[3].capability.fd == PH_IPC_NO_FD && calls == 2);
    assert(ph_device_grant_take(&output, &bundle, &package, &authority) == -EBUSY);
    assert(ph_device_grant_close(&output, 6) == -ESTALE && calls == 2);
    close_result = PACHA_BAD_FD;
    assert(ph_device_grant_close(&output, 7) == -EBADF && output.fd == 100);
    close_result = 0;
    assert(!ph_device_grant_close(&output, 7) && !output.owned && output.generation == 7);
    assert(ph_device_grant_take(&output, &bundle, &package, &authority) == -ESTALE);
    assert(!ph_device_grant_close(&output, 7) && calls == 4);
    prepare_count(2);
    struct ph_device_grant first = {0}, second = {0};
    assert(!ph_device_grant_take(&first, &bundle, &package, &authority));
    authority.object_id = 24; authority.native_device = 43; window.id = 43;
    assert(!ph_device_grant_take(&second, &bundle, &package, &authority));
    assert(first.fd == 100 && second.fd == 101 &&
        bundle.items[3].capability.fd == PH_IPC_NO_FD &&
        bundle.items[4].capability.fd == PH_IPC_NO_FD);
    assert(!ph_device_grant_close(&first, 7) && !ph_device_grant_close(&second, 7));
    puts("kobox2 device grant import: PASS identity rights ownership failure-retention");
    return 0;
}
