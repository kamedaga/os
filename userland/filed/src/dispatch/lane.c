/* SPDX-License-Identifier: MIT */
#include "backend.h"
#include "filed/direct.h"
#include <string.h>

/* 管理端は一つのディスパッチャで直列化する。直前に完了した通常要求の
 * 通知が残っている場合も、対象キューの応答を受け取るまで待つ。 */
static int wait_lane(struct ph_ipc *ipc, uint64_t id, uint64_t operation)
{
    for (;;) {
        struct ph_ipc_packet reply = {0};
        int rc = ph_ipc_receive_wait(ipc, ipc->generation, &reply, PACHA_FOREVER);
        if (rc)
            return rc;
        if (reply.fd_count) {
            ph_ipc_packet_release(&reply);
            return -EPROTO;
        }
        if (!reply.correlation &&
            (reply.operation == PH_FS_OWNER_NOTIFY || reply.operation == PH_FS_QUEUE_NOTIFY))
            continue;
        return reply.operation == operation && reply.correlation == id && !reply.value ? 0
                                                                                       : -EPROTO;
    }
}

int filed_detach(filed_runtime_t *rt, struct filed_file *file)
{
    struct ph_ipc *ipc = &rt->storage->session.ipc;
    struct ph_ipc_packet release = {.operation = PH_FS_CLIENT_RELEASE,
                                    .generation = ipc->generation,
                                    .correlation = file->lane};
    int rc = ph_ipc_send(ipc, &release);
    if (!rc)
        rc = wait_lane(ipc, file->lane, PH_FS_CLIENT_RELEASED);
    if (rc)
        rt->storage_generation = 0;
    file->lane = 0;
    return rc;
}

static int bind_lane(filed_runtime_t *rt,
                     struct filed_file *file,
                     const struct file_binding *binding,
                     int memory,
                     int bell)
{
    struct ph_ipc *ipc = &rt->storage->session.ipc;
    struct ph_ipc_packet prepare = {.operation = PH_FS_CLIENT_PREPARE,
                                    .generation = ipc->generation,
                                    .correlation = binding->config.channel_id,
                                    .value = binding->client};
    int rc = ph_ipc_send(ipc, &prepare);
    if (rc)
        return rc;
    file->lane = prepare.correlation;
    struct ph_ipc_packet bind = {
        .operation = PH_FS_CLIENT_BIND,
        .generation = ipc->generation,
        .correlation = file->lane,
        .value = binding->config.arena_bytes,
        .fd_count = 2,
        .fds = {{memory, PH_FS_QUEUE_RIGHTS}, {bell, PH_FS_CLIENT_DOORBELL_RIGHTS}}};
    rc = ph_ipc_send(ipc, &bind);
    if (rc) {
        filed_detach(rt, file);
        return rc;
    }
    rc = wait_lane(ipc, file->lane, PH_FS_CLIENT_BOUND);
    if (rc)
        rt->storage_generation = 0;
    return rc;
}

int filed_attach(filed_runtime_t *rt, struct filed_file *file, struct ipc_inbox *box)
{
    if (!rt->actor)
        return -EPERM;
    if (file->opened || file->lane)
        return -EBUSY;
    if (file_reserve_fds(PACHA_IPC_FDS + 4))
        return -EMFILE;
    struct filed_storage_owner *owner = rt->storage;
    if (owner->last_lane == UINT64_MAX)
        return -EOVERFLOW;
    struct file_binding binding = {.config = owner->session.data.channel.config,
                                   .client = rt->actor->id,
                                   .credential = rt->actor->credential_generation};
    binding.config.channel_id = ++owner->last_lane;
    size_t bytes, offset;
    int rc = ph_fs_channel_layout(&binding.config, &bytes, &offset);
    if (rc)
        return rc;
    uint64_t rights = PH_FS_CLIENT_DOORBELL_RIGHTS | PACHA_R_TRANSFER;
    struct pacha_pair pair;
    rc = ipc_pair(1, rights, rights, &pair);
    if (rc)
        return -EMFILE;
    /* 未検証の共有メモリをサンドボックスの初期化に使わない。
     * ヘッダを作り、バインドが確定してからクライアントへ公開する。 */
    struct pacha_alloc a = {{PACHA_NO_FD, 0, PH_FS_QUEUE_RIGHTS | PACHA_R_TRANSFER}, bytes};
    int memory = pacha_sys_memory_create(a);
    struct ph_storage_queue initial = {0};
    rc = memory < 0 ? -ENOMEM : ph_storage_queue_map(&initial, &binding.config, memory);
    if (ph_storage_queue_close(&initial))
        rc = -EIO;
    if (!rc)
        rc = bind_lane(rt, file, &binding, memory, pair.second);
    if (!rc) {
        memcpy(file->window, &binding, sizeof binding);
        struct file_response response = {0};
        struct pacha_message message;
        ipc_message(&message, &response, sizeof response);
        ipc_attach(&message, memory, PH_FS_QUEUE_RIGHTS);
        ipc_attach(&message, pair.first, PH_FS_CLIENT_DOORBELL_RIGHTS);
        rc = ipc_reply(box, &message);
        if (rc)
            filed_detach(rt, file);
    }
    if (memory >= 0)
        pacha_sys_fd_close(memory);
    pacha_sys_fd_close(pair.first);
    pacha_sys_fd_close(pair.second);
    return rc;
}
