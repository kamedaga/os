/* SPDX-License-Identifier: MIT */
#include "../include/filed/direct.h"
#include <errno.h>
#include <stdlib.h>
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
    return ph_ipc_notify_wait(d->bell, PACHA_FOREVER);
}

int file_direct_open(int port, struct file_direct *d)
{
    *d = (struct file_direct){.bell = PACHA_NO_FD};
    /* セッションの端点と ATTACH のメモリ・通知端を同時に保持する。 */
    if (file_reserve_fds(3)) {
        return -EMFILE;
    }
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
        if (!rc) {
            d->bell = ipc_detach(&box, 1);
            /* 専用キューでは次の要求までに相手が休眠すると、短い連続
             * 操作が毎回通知待ちになる。別 CPU で応答できる場合だけ
             * ポーリングを延ばす。単一 CPU ではすぐ実行権を譲る。 */
            struct pacha_system_info info;
            if (!pacha_sys_system_info(&info))
                d->queue.channel.spin_ticks = info.cpus > 1 ? 150000 : 0;
        }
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

int file_direct_call_split(struct file_direct *d,
                           const void *input,
                           size_t size,
                           kb2_fs_response_t *reply,
                           void *data,
                           size_t capacity,
                           size_t *used)
{
    const struct ph_fs_channel_wait wait = {d, notify, wait_used};
    return ph_fs_channel_call_split(&d->queue.channel, input, size, reply, data, capacity, used,
                                    &wait);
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

static long write_request(struct file_direct *lane, uint64_t handle, const void *data, size_t length)
{
    size_t bytes = KB2_FILESYSTEM_REQUEST_SIZE + length;
    kb2_fs_request_t request = {
        .opcode = KB2_FILESYSTEM_OP_WRITE,
        .client = lane->binding.client,
        .credential_generation = lane->binding.credential,
        .generation = lane->binding.config.generation,
        .sequence = 1,
        .handle = handle,
        .length = length,
        .data = {.offset = KB2_FILESYSTEM_REQUEST_SIZE, .length = length},
    };
    unsigned char *input = malloc(bytes);
    if (!input) {
        return -ENOMEM;
    }

    unsigned char output[KB2_FILESYSTEM_RESPONSE_SIZE];
    size_t used;
    int error = kb2_fs_request_encode(input, KB2_FILESYSTEM_REQUEST_SIZE, bytes, &request);
    if (!error) {
        memcpy(input + KB2_FILESYSTEM_REQUEST_SIZE, data, length);
        error = file_direct_call(lane, input, bytes, output, sizeof output, &used);
    }
    free(input);
    if (error) {
        return error;
    }

    kb2_fs_response_t reply;
    if (kb2_fs_response_decode(output, used, &reply) ||
        !kb2_fs_response_matches(&reply, &request) || reply.data_length ||
        reply.result > (int64_t)length) {
        return -EPROTO;
    }
    return reply.result;
}

long file_write_once(int port, uint64_t handle, const void *data, size_t length)
{
    if (!length) {
        return 0;
    }
    if (!data || length > UINT32_MAX - KB2_FILESYSTEM_REQUEST_SIZE) {
        return -EINVAL;
    }

    struct file_direct lane;
    int error = file_direct_open(port, &lane);
    if (error) {
        return error;
    }

    /* 書き込み後の切断失敗を再試行可能な書き込みエラーに変換しない。 */
    long written = write_request(&lane, handle, data, length);
    file_direct_close(&lane);
    return written;
}
