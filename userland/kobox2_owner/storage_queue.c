/* SPDX-License-Identifier: MIT */
#include "storage_queue.h"
#include <pacha/native.h>
#include "../../musl/pachaos/include/pachaos/start.h"
#include <kobox2/virtqueue_x86_64.h>
#include <stdlib.h>
#include <errno.h>

static int notify(void *context, uint32_t id)
{
    struct ph_storage_queue *q = context;
    struct ph_ipc *ipc = q->ipc;
    struct ph_ipc_packet packet = {
        .operation = q->management ? PH_FS_OWNER_NOTIFY : PH_FS_QUEUE_NOTIFY, .generation = ipc->generation, .value = id,
    };
    return ph_ipc_send(ipc, &packet);
}

static int wait_used(void *context, uint32_t id)
{
    struct ph_storage_queue *q = context;
    struct ph_ipc *ipc = q->ipc;
    struct ph_ipc_packet packet = {0};
    int rc = ph_ipc_receive_wait(ipc, ipc->generation, &packet, UINT64_MAX);
    if (rc) return rc;
    /* 共有写像のFDとリングの完了は別々に届く。先着したFDは要求側に預ける。 */
    if (packet.operation == PH_FS_SHARED_ATTACHMENT && q->attachment &&
        !q->attachment->operation) {
        *q->attachment = packet;
        return -EAGAIN;
    }
    /* 応答を直接観測した後で前の通知が届く場合がある。別レーンの通知でも
     * 呼出中のusedリングを再検査し、通知そのものを完了の根拠にはしない。 */
    if (packet.correlation || packet.fd_count ||
        (packet.operation != PH_FS_OWNER_NOTIFY && packet.operation != PH_FS_QUEUE_NOTIFY))
        rc = -EPROTO;
    else if (packet.operation != (q->management ? PH_FS_OWNER_NOTIFY : PH_FS_QUEUE_NOTIFY))
        rc = -EAGAIN;
    else if (packet.value != id) rc = -EPROTO;
    if (ph_ipc_packet_release(&packet)) {
        ipc->rejected = packet;
        ipc->admitted = 0;
        return -EIO;
    }
    return rc;
}

int ph_storage_queue_exchange(struct ph_storage_queue *q, const void *request, size_t length,
                              void *response, size_t capacity, size_t *used)
{
    const struct ph_fs_channel_wait wait = {q, notify, wait_used};
    return ph_fs_channel_call(&q->channel, request, length, response, capacity, used, &wait);
}

int ph_storage_queue_call(struct ph_storage_queue *q, const void *request, size_t length,
                          kb2_fs_response_t *response, void *data, size_t capacity, size_t *used)
{
    const struct ph_fs_channel_wait wait = {q, notify, wait_used};
    return ph_fs_channel_call_split(&q->channel, request, length, response, data, capacity, used, &wait);
}

int ph_storage_queue_map(struct ph_storage_queue *q, const struct ph_fs_channel_config *config, int fd)
{
    size_t offset;
    if (!q || q->base || q->slots || q->owners || !config) return -EINVAL;
    int rc = ph_fs_channel_layout(config, &q->size, &offset);
    if (rc) return rc;
    q->slots = calloc(config->queue_size, sizeof(*q->slots));
    q->owners = calloc(config->queue_size, sizeof(*q->owners));
    if (!q->slots || !q->owners) return -ENOMEM;
    const unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {.address = 0x60000000, .bytes = q->size, .source = fd,
        .placement = PACHA_HINT, .protection = rw, .ceiling = rw};
    struct pacha_list list = {(uintptr_t)&map, 1};
    struct pacha_value address;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, list, &address, 1)) return -ENOMEM;
    q->base = (void *)address.value;
    return ph_fs_channel_bind(&q->channel, q->base, q->size, config, KB2_VQ_DRIVER,
                                 &kb2_vq_x86_64_atomics, q->slots, q->owners);
}

static int bind_queue(struct ph_storage_queue *q, const struct ph_fs_channel_config *config, int fd)
{
    int rc = ph_storage_queue_map(q, config, fd);
    if (rc) return rc;
    struct ph_ipc_packet bind = {
        .operation = q->management ? PH_FS_OWNER_BIND : PH_FS_QUEUE_BIND, .generation = config->generation, .value = config->channel_id,
        .fd_count = 1, .fds = {{fd, PH_FS_QUEUE_RIGHTS}},
    };
    return ph_ipc_send(q->ipc, &bind);
}

int ph_storage_queue_open(struct ph_storage_queue *q, struct ph_ipc *ipc,
                          const struct ph_fs_channel_config *config, int management)
{
    size_t offset;
    if (!q || q->ipc || !ipc || !config || ipc->generation != config->generation) return -EINVAL;
    int rc = ph_fs_channel_layout(config, &q->size, &offset);
    if (rc) return rc;
    q->ipc = ipc;
    q->management = management;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, PH_FS_QUEUE_RIGHTS | PACHA_R_TRANSFER}, q->size};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) return -ENOMEM;
    rc = bind_queue(q, config, fd);
    int closed = pacha_sys_fd_close(fd);
    return rc ? rc : closed;
}

int ph_storage_queue_close(struct ph_storage_queue *q)
{
    if (q->base) {
        struct pacha_range range = {(uintptr_t)q->base, q->size};
        if (pacha_sys_memory_unmap(PACHA_LIBC_SELF, range)) return -EIO;
    }
    free(q->slots);
    free(q->owners);
    *q = (struct ph_storage_queue){0};
    return 0;
}
