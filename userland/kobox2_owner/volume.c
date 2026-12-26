#include "volume.h"
#include "handoff.h"
#include "../storage/include/storage/bootstrap.h"
#include <errno.h>

static int record(const struct ph_bootfs *archive, const char *name, void *out, size_t size)
{
    const unsigned char *data;
    size_t length;
    int rc = ph_bootfs_find(archive, name, &data, &length);
    if (rc) return rc;
    if (length != size) return -EINVAL;
    memcpy(out, data, size);
    return 0;
}

static int configure_storage(const struct ph_bootfs *archive, struct ph_sandbox_config *config)
{
    uint64_t limits[3];
    int rc = record(archive, "/etc/pacha/storage-policy", limits, sizeof limits);
    if (rc) return rc;
    if (!limits[0]) {
        struct pacha_system_info info;
        rc = pacha_sys_system_info(&info);
        if (rc) return rc;
        limits[0] = info.pages * info.page_bytes;
    }
    if (!limits[0] || limits[0] % 4096 || limits[1] < 2 || limits[1] > 32768 ||
        (limits[1] & (limits[1] - 1)) || !limits[2]) return -EINVAL;
    struct pacha_resource device;
    rc = pacha_sys_device_inspect(PACHA_BOOT_STORAGE, (struct pacha_value){PACHA_DMA_INFO}, &device);
    if (rc) return rc;
    if (device.kind != PACHA_DMA_WINDOW || !device.bytes) return -ENODEV;
    *config = (struct ph_sandbox_config){
        .size = sizeof *config, .device = {.generation = 1, .object_id = 1,
            .native_device = device.id, .slot_id = 1, .node_id = 1},
        .resource_count = 1, .storage_device_count = 1,
        .storage_devices_address = PH_SANDBOX_STORAGE_DEVICES_ADDRESS,
        .fs_root_kind = PH_FS_ROOT_DISK, .fs_channel_id = 1, .fs_owner_channel_id = 2,
        .ram_bytes = limits[0], .fs_queue_size = limits[1], .fs_arena_bytes = limits[2],
    };
    rc = record(archive, "/etc/pacha/root-partuuid", config->root_partuuid, sizeof config->root_partuuid);
    if (!rc) rc = record(archive, "/etc/pacha/root-uuid", config->root_uuid, sizeof config->root_uuid);
    if (rc) return rc;
    if (!storage_root_uuid_valid(config->root_uuid) || !storage_root_uuid_valid(config->root_partuuid))
        return -EINVAL;
    /* Only the trusted BootFS can select a second partition. Older images
     * without an ESP record retain their root-only storage policy. */
    rc = record(archive, "/etc/pacha/esp-partuuid", config->esp_partuuid,
                sizeof config->esp_partuuid);
    if (rc == -ENOENT) {
        rc = record(archive, "/etc/pacha/esp-check-partuuid", config->esp_partuuid,
                    sizeof config->esp_partuuid);
        if (!rc) config->userspace_esp = 1;
    }
    if (rc != -ENOENT) {
        if (rc) return rc;
        if (!storage_root_uuid_valid(config->esp_partuuid) ||
            !memcmp(config->root_partuuid, config->esp_partuuid, sizeof config->esp_partuuid))
            return -EINVAL;
    }
    const unsigned char *type;
    size_t length;
    rc = ph_bootfs_find(archive, "/etc/pacha/root-fstype", &type, &length);
    if (rc) return rc;
    if (!length || length >= sizeof config->root_fstype || memchr(type, 0, length)) return -EINVAL;
    memcpy(config->root_fstype, type, length);
    return storage_root_fstype_valid(config->root_fstype) ? 0 : -EINVAL;
}

static int control(void *queue, const void *wire, size_t n, kb2_fs_response_t *reply,
                   void *data, size_t capacity, size_t *used)
{
    return ph_storage_queue_call(queue, wire, n, reply, data, capacity, used);
}

/* 途中で起動に失敗しても呼出側がph_storage_stopでセッションを回収する。 */
int ph_volume_start(struct ph_storage_session *session, struct ph_vfs *reader, struct ph_vfs *data)
{
    struct ph_bootfs archive = {0};
    int rc = ph_bootfs_open(&archive, PACHA_BOOT_MODULE, 0);
    if (rc) return rc;
    struct ph_sandbox_config config;
    struct ph_storage_package package = {0};
    rc = configure_storage(&archive, &config);
    if (!rc && session->child.task >= 0) {
        /* キューの寿命と要求番号は各所有者で閉じる。装置とマウントは共通。 */
        config.identity.generation = config.device.generation;
        rc = ph_ipc_init(&session->ipc, PH_MOUNT_PORT, config.identity.generation);
        if (!rc) {
            session->ready = 1;
            struct ph_fs_channel_config lane = {config.identity.generation, config.fs_owner_channel_id,
                config.fs_arena_bytes, config.fs_queue_size};
            rc = ph_storage_queue_open(&session->queue, &session->ipc, &lane, 1);
        }
    } else if (!rc) {
        session->bootstrap = !data;
        package.root_type = config.root_fstype;
        rc = ph_storage_package_open(&package, &archive, 0);
        if (!rc) rc = ph_storage_grant(&package, config.device.generation, PACHA_BOOT_STORAGE);
        if (!rc) {
            config.identity = package.identity;
            config.artifact_count = package.artifact_count;
            rc = ph_storage_start(session, &package, &config);
        }
    }
    if (!rc && data) {
        struct ph_fs_channel_config lane = {config.identity.generation, config.fs_channel_id,
            config.fs_arena_bytes, config.fs_queue_size};
        rc = ph_storage_queue_open(&session->data, &session->ipc, &lane, 0);
        if (!rc) *data = (struct ph_vfs){.context = &session->data,
            .generation = config.identity.generation, .arena = config.fs_arena_bytes, .call = control};
    }
    int closed = ph_storage_package_close(&package);
    int unmapped = ph_bootfs_close(&archive);
    if (!rc) rc = closed ? closed : unmapped;
    if (!rc) *reader = (struct ph_vfs){.context = &session->queue,
        .generation = config.identity.generation, .arena = config.fs_arena_bytes, .call = control};
    if (!rc && session->bootstrap) {
        reader->context = session;
        reader->call = ph_storage_boot_call;
    }
    return rc;
}
