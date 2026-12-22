// SPDX-License-Identifier: MIT
#include "storage_session.h"
#include <errno.h>

/* 正規の管理キューは FileD が新規に bind する。起動中の各要求は既存の
 * 単発交換に載せ、解放確認まで受けてから次の要求へ進む。 */
static int send(struct ph_storage_session *s, unsigned op, uint64_t value, int fd)
{
    struct ph_ipc_packet packet = {
        .operation = op, .generation = s->ipc.generation,
        .correlation = s->temporary.channel_id, .value = value,
    };
    if (fd >= 0) {
        packet.fd_count = 1;
        packet.fds[0] = (struct ph_ipc_fd){fd, PH_FS_QUEUE_RIGHTS};
    }
    return ph_ipc_send(&s->ipc, &packet);
}

static int notify(void *context, uint32_t id)
{
    return send(context, PH_FS_EXCHANGE_NOTIFY, id, -1);
}

static int receive(struct ph_storage_session *s, int retiring, uint32_t id)
{
    uint64_t now;
    int rc = ph_ipc_now(&now);
    if (rc) return rc;
    for (;;) {
        struct ph_ipc_packet p = {0};
        rc = ph_ipc_receive_wait(&s->ipc, s->ipc.generation, &p, now + UINT64_C(30000000000));
        if (rc) return rc;
        if (p.fd_count || p.correlation != s->temporary.channel_id) {
            if (ph_ipc_packet_release(&p)) s->ipc.rejected = p;
            return -EPROTO;
        }
        if (retiring && p.operation == PH_FS_EXCHANGE_RELEASED && !p.value) return 0;
        if (p.operation != PH_FS_EXCHANGE_NOTIFY || p.value != id) return -EPROTO;
        /* リングで先に完了を確認した場合、解放応答より前に通知が残る。 */
        if (!retiring) return 0;
    }
}

static int wait_used(void *context, uint32_t id)
{
    return receive(context, 0, id);
}

int ph_storage_boot_call(void *context, const void *wire, size_t n, kb2_fs_response_t *reply,
                         void *data, size_t capacity, size_t *used)
{
    struct ph_storage_session *s = context;
    struct ph_fs_channel_config *config = &s->temporary;
    if (config->channel_id == UINT64_MAX) return -EOVERFLOW;
    ++config->channel_id;
    size_t bytes, offset;
    int rc = ph_fs_channel_layout(config, &bytes, &offset);
    if (rc) return rc;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, PH_FS_QUEUE_RIGHTS | PACHA_R_TRANSFER}, bytes};
    int fd = pacha_sys_memory_create(alloc);
    if (fd < 0) return -ENOMEM;
    rc = ph_storage_queue_map(&s->queue, config, fd);
    if (!rc) rc = send(s, PH_FS_EXCHANGE_OWNER_PREPARE, 0, -1);
    if (!rc) rc = send(s, PH_FS_EXCHANGE_BIND, config->arena_bytes, fd);
    int closed = pacha_sys_fd_close(fd);
    if (rc || closed) return rc ? rc : closed;

    struct ph_fs_channel *channel = &s->queue.channel;
    const struct ph_fs_channel_wait wait = {s, notify, wait_used};
    rc = ph_fs_channel_call_split(channel, wire, n, reply, data, capacity, used, &wait);
    if (!rc) rc = send(s, PH_FS_EXCHANGE_RELEASE, 0, -1);
    if (!rc) rc = receive(s, 1, channel->queue.used_notification_id);
    /* 失敗時は sandbox 停止後に ph_storage_stop が回収する。 */
    return rc ? rc : ph_storage_queue_close(&s->queue);
}
