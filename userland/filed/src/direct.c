/* SPDX-License-Identifier: MIT */
#include "../include/filed/direct.h"
#include <errno.h>
#include <string.h>

static int notify(void *context, uint32_t id)
{
    (void)id;
    struct file_direct *d = context;
    return ph_ipc_notify(&(struct ph_ipc_notice){d->bell});
}

static int wait_used(void *context, uint32_t id)
{
    (void)id;
    struct file_direct *d = context;
    int rc = ph_ipc_wait(&d->bell, 1, 0, 1, PACHA_FOREVER);
    if (rc < 0)
        return rc;
    return ph_ipc_notify_consume(d->bell);
}

int file_direct_open(int port, struct file_direct *d)
{
    *d = (struct file_direct){.bell = PACHA_NO_FD};
    int rc = file_session(port, &d->session);
    if (rc)
        return rc;
    struct file_request q = {.op = FILE_ATTACH};
    struct pacha_message msg;
    ipc_message(&msg, &q, sizeof q);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct file_response), 2, PACHA_FOREVER};
    rc = ipc_call(d->session.fd, &msg, limit, &box);
    struct file_response reply = {.result = -EPROTO};
    if (!rc && box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    rc = reply.result < 0 ? reply.result : -EPROTO;
    if (!reply.result && box.delivery.message.count == 2) {
        memcpy(&d->binding, d->session.window, sizeof d->binding);
        rc = ph_storage_queue_map(&d->queue, &d->binding.config, box.delivery.message.fd[0]);
        if (!rc)
            d->bell = ipc_detach(&box, 1);
    }
    ipc_release(&box);
    if (rc)
        file_direct_close(d);
    return rc;
}

int file_direct_call(struct file_direct *d,
                     const void *input,
                     size_t size,
                     void *output,
                     size_t capacity,
                     size_t *used)
{
    const struct ph_fs_channel_wait wait = {d, notify, wait_used};
    return ph_fs_channel_call(&d->queue.channel, input, size, output, capacity, used, &wait);
}

int file_direct_close(struct file_direct *d)
{
    /* RELEASEDを受信するまで通知端と共有領域の参照を維持する。 */
    int rc = file_close(&d->session);
    if (d->bell >= 0)
        pacha_sys_fd_close(d->bell);
    d->bell = PACHA_NO_FD;
    int closed = ph_storage_queue_close(&d->queue);
    return rc ? rc : closed;
}
