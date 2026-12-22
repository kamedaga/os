#pragma once
#include "credential_memory.h"
#include <errno.h>
#include <string.h>

/* 発行端を渡さず、指定した資格情報の利用端だけを取り出す。 */
static inline int file_issue(int issuer, int memory, unsigned count,
                             unsigned operation, uint64_t *registration)
{
    _Static_assert(sizeof(struct file_identity) <= PACHA_IPC_BYTES,
                   "File identity too large");

    struct file_identity request = {operation, count};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    ipc_attach(&msg, memory, FILE_ID_READ);

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct file_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 1, PACHA_FOREVER};

    int error = ipc_call(issuer, &msg, limit, &box);
    if (!error && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }

    int fd = -EIO;
    if (reply.result < 0) {
        fd = reply.result;
    } else if (box.delivery.message.count == 1) {
        fd = ipc_detach(&box, 0);
        if (registration) {
            *registration = reply.client;
        }
    }

    ipc_release(&box);

    return fd;
}

static inline int file_derive_memory(int issuer, int memory, unsigned count)
{
    return file_issue(issuer, memory, count, FILE_DERIVE, NULL);
}

static inline int file_derive_as(int issuer, const struct file_credentials *ids, unsigned op)
{
    struct file_credentials *copy;
    int fd = credential_memory(ids->count, &copy);
    if (fd < 0) {
        return fd;
    }

    memcpy(copy, ids, credential_bytes(ids->count));
    credential_unmap(copy, ids->count);
    int port = file_issue(issuer, fd, ids->count, op, NULL);
    pacha_sys_fd_close(fd);

    return port;
}

static inline int file_derive(int issuer, const struct file_credentials *ids)
{
    return file_derive_as(issuer, ids, FILE_DERIVE);
}

static inline int file_derive_selinux(int issuer, const struct file_credentials *ids)
{
    return file_derive_as(issuer, ids, FILE_DERIVE_SELINUX);
}

static inline int file_revoke(int issuer, uint64_t registration)
{
    struct file_request request = {
        .op = FILE_REVOKE,
        .directory = registration,
    };

    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct file_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};

    int error = ipc_call(issuer, &msg, limit, &box);
    if (!error && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }

    ipc_release(&box);
    return reply.result;
}
