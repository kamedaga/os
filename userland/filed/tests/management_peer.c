/* SPDX-License-Identifier: MIT */
/* 本物の管理IPCの符号化・検査を通し、特権命令だけをテストの相手に置き換える。 */
#include "../../../abi/include/pacha/syscall.h"
#include "../../kobox2_adapter/ipc.h"
#include <assert.h>
#include <string.h>

extern int test_exchange(struct ph_ipc_packet *, int send, uint64_t deadline);
extern int test_close(int fd);

#define PACHA_ABI_INVOKE_H

static int64_t pacha_invoke(uint64_t group,
                            uint64_t op,
                            int64_t fd,
                            const void *input,
                            uint64_t size,
                            void *output,
                            uint64_t capacity)
{
    if (group == PACHA_SYS_FD) {
        assert(op == PACHA_FD_CLOSE);
        return test_close(fd);
    }
    assert(group == PACHA_SYS_IPC && fd == 60);
    struct ph_ipc_packet packet = {0};
    if (op == PACHA_IPC_SEND) {
        const struct pacha_message *msg = input;
        assert(size == sizeof *msg && msg->size == 32 && msg->count <= PACHA_IPC_FDS);
        memcpy(&packet, msg->data, msg->size);
        packet.fd_count = msg->count;
        for (unsigned i = 0; i < msg->count; ++i)
            packet.fds[i] = (struct ph_ipc_fd){msg->fd[i], msg->rights[i]};
        return test_exchange(&packet, 1, 0);
    }
    const struct pacha_receive *limit = input;
    assert(op == PACHA_IPC_RECEIVE && size == sizeof *limit && limit->fds == PACHA_IPC_FDS);
    int rc = test_exchange(&packet, 0, limit->deadline);
    if (rc)
        return rc;
    struct pacha_delivery *reply = output;
    assert(capacity == sizeof *reply && packet.fd_count <= limit->fds);
    *reply = (struct pacha_delivery){.reply = PACHA_NO_FD};
    reply->message.size = 32;
    memcpy(reply->message.data, &packet, 32);
    reply->message.count = packet.fd_count;
    for (unsigned i = 0; i < packet.fd_count; ++i) {
        reply->message.fd[i] = packet.fds[i].fd;
        reply->message.rights[i] = packet.fds[i].rights;
    }
    return 0;
}

#include "../../kobox2_adapter/ipc.c"
