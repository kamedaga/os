/* SPDX-License-Identifier: MIT */
#include "storage_session.h"
#include "../kobox2_adapter/lifecycle_message.h"
#include <pacha/channel.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int spawn(struct ph_storage_session *s, const struct ph_storage_package *pkg,
                 const struct ph_sandbox_config *config, const char *name)
{
    struct capsule_blob blobs[] = {
        {PH_SANDBOX_CONFIG_ADDRESS, config, sizeof *config},
        {PH_SANDBOX_STORAGE_DEVICES_ADDRESS, &config->device, sizeof config->device},
    };
    struct capsule_spec spec = {
        .name = name, .transfer_task = s->bootstrap, .elf = pkg->sandbox, .size = pkg->sandbox_size,
        .load_bias = 0x30000000, .self_rights = PACHA_R_SPAWN,
        .inherit_affinity = 1,
        .blobs = blobs, .blob_count = config->storage_device_count ? 2 : 1,
    };
    if (config->firmware_size) {
        if (!pkg->firmware || config->storage_device_count) {
            return -EINVAL;
        }
        blobs[1] = (struct capsule_blob){
            PH_SANDBOX_FIRMWARE_ADDRESS, pkg->firmware, config->firmware_size,
        };
        spec.blob_count = 2;
    }
    struct pacha_pair pair;
    uint64_t owner = PH_IPC_CHANNEL_RIGHTS | (s->bootstrap ? PACHA_R_TRANSFER : 0);
    int rc = ipc_pair(8, owner, PH_IPC_CHANNEL_RIGHTS | PACHA_R_TRANSFER, &pair);
    if (rc) return rc;
    rc = ph_ipc_init(&s->ipc, pair.first, config->identity.generation);
    if (rc) pacha_sys_fd_close(pair.first);
    if (!rc) rc = capsule_grant(&spec, 2, 2, PACHA_R_WRITE);
    if (!rc) rc = capsule_grant(&spec, pair.second, PH_SANDBOX_CHANNEL_FD, PH_IPC_CHANNEL_RIGHTS);
    if (!rc) rc = capsule_task_spawn(&spec, &s->child);
    /* 子が異常終了したときに受信側が切断を観測できるよう、親に送信端を残さない。 */
    int closed = pacha_sys_fd_close(pair.second);
    return rc ? rc : closed;
}

static int transfer(struct ph_ipc *ipc, const struct ph_storage_package *pkg, uint64_t deadline)
{
    struct ph_bootstrap_sender sender = {0};
    int rc = ph_bootstrap_sender_init(&sender, ipc->generation, pkg->items,
                                       pkg->artifact_count, !pkg->ram_root);
    while (!rc && !sender.finished) {
        rc = ph_bootstrap_send_next(&sender, ipc);
        if (rc == -EAGAIN) {
            rc = ph_ipc_wait(&ipc->fd, 1, 1, 0, deadline);
            if (!rc) return -ETIMEDOUT;
            if (rc > 0) rc = 0;
        }
    }
    if (rc) return rc;
    for (;;) {
        struct ph_ipc_packet packet = {0};
        rc = ph_ipc_receive_wait(ipc, ipc->generation, &packet, deadline);
        if (rc) return rc;
        if (packet.fd_count) {
            if (ph_ipc_packet_release(&packet)) ipc->rejected = packet;
            return -EPROTO;
        }
        if (packet.operation == PH_LIFECYCLE_PROGRESS) continue;
        if (packet.operation == PH_LIFECYCLE_READY && !packet.correlation && !packet.value) return 0;
        fprintf(stderr, "[kobox2] startup error op=%lx source=%lx detail=%lx\n",
                packet.operation, packet.correlation, packet.value);
        /* 上位32ビットは障害箇所、下位32ビットはLinux側の負のerrno。 */
        int32_t detail = (int32_t)packet.value;
        if (packet.operation == PH_LIFECYCLE_READY && detail < 0 && detail >= -4095)
            return detail;
        return -EPROTO;
    }
}

int ph_driver_start(struct ph_storage_session *s, const struct ph_storage_package *pkg,
                    const struct ph_sandbox_config *config, const char *name)
{
    uint64_t now;
    int rc = ph_ipc_now(&now);
    if (!rc) rc = spawn(s, pkg, config, name);
    if (!rc) rc = transfer(&s->ipc, pkg, now + UINT64_C(60000000000));
    if (!rc) s->ready = 1;
    return rc;
}

int ph_storage_start(struct ph_storage_session *s, const struct ph_storage_package *pkg,
                     const struct ph_sandbox_config *config)
{
    if (s->child.task >= 0 || s->ipc.owned || !pkg->items || !config->identity.generation ||
        config->storage_device_count != (size_t)!pkg->ram_root ||
        config->resource_count != config->storage_device_count ||
        config->artifact_count != pkg->artifact_count) return -EINVAL;
    int rc = ph_driver_start(s, pkg, config, "storage");
    if (rc) return rc;
    struct ph_fs_channel_config lane = {
        config->identity.generation, config->fs_owner_channel_id,
        config->fs_arena_bytes, config->fs_queue_size,
    };
    if (s->bootstrap) {
        s->temporary = lane;
        return 0;
    }
    return ph_storage_queue_open(&s->queue, &s->ipc, &lane, 1);
}

int ph_storage_stop(struct ph_storage_session *s)
{
    int rc = 0;
    if (s->child.task >= 0) {
        uint64_t now;
        rc = ph_ipc_now(&now);
        if (!rc && s->ready) {
            struct ph_ipc_packet stop = {
                .operation = PH_LIFECYCLE_QUIESCE, .generation = s->ipc.generation, .correlation = 1,
            };
            rc = ph_ipc_send(&s->ipc, &stop);
        }
        int result = 0;
        if (!rc && s->ready) rc = capsule_task_wait(&s->child, now + UINT64_C(30000000000), &result);
        if (rc || !s->ready) {
            /* 起動失敗時にもTaskの終了前に共有領域や装置を次の所有者に渡さない。 */
            capsule_task_terminate(&s->child, 1);
            int waited = capsule_task_wait(&s->child, UINT64_MAX, &result);
            if (waited) return waited;
        }
        if (!rc && result) rc = -EIO;
        int closed = capsule_task_close(&s->child);
        if (!rc) rc = closed;
    }
    int unmapped = ph_storage_queue_close(&s->queue);
    int data = ph_storage_queue_close(&s->data);
    if (!unmapped) unmapped = data;
    int closed = s->ipc.owned ? ph_ipc_destroy(&s->ipc, s->ipc.generation) : 0;
    s->ready = 0;
    return rc ? rc : unmapped ? unmapped : closed;
}
