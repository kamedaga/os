#pragma once
#include "wire.h"
#include <errno.h>
#include <string.h>

/* 発行端を渡さず、指定した資格情報の利用端だけを取り出す。 */
static inline int file_derive(int issuer, const struct file_credentials *ids)
{
    _Static_assert(sizeof(struct file_identity) <= PACHA_IPC_BYTES, "File identity too large");
    struct file_identity request = {FILE_DERIVE, *ids};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct file_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};
    if (!ipc_call(issuer, &msg, limit, &box) && box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    int fd = reply.result < 0 ? (int)reply.result :
             box.delivery.message.count == 1 ? ipc_detach(&box, 0) : -EIO;
    ipc_release(&box);
    return fd;
}
