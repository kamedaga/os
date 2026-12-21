/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "kobox2_invoke.h"
#include "../userland/kobox2_adapter/ipc.c"

static struct pacha_fd_info info = {.type = PACHA_ENDPOINT, .rights = PH_IPC_CHANNEL_RIGHTS};
static struct pacha_delivery next = {.reply = -1};
static unsigned closed[16];
static int fail_close = -1, result;
static uint64_t deadline;

static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *in,
                        uint64_t size, void *out, uint64_t capacity)
{
    assert(fd >= 0 && fd < 16);
    if (group == PACHA_SYS_FD) {
        if (op == PACHA_FD_CLOSE) {
            ++closed[fd];
            return fd == fail_close ? PACHA_BAD_FD : PACHA_OK;
        }
        assert(op == PACHA_FD_INSPECT && capacity == sizeof info);
        memcpy(out, &info, sizeof info);
        return PACHA_OK;
    }
    assert(group == PACHA_SYS_IPC);
    switch (op) {
    case PACHA_IPC_SEND:
        assert(size == sizeof next.message);
        if (!result) memcpy(&next.message, in, size);
        break;
    case PACHA_IPC_RECEIVE: {
        const struct pacha_receive *request = in;
        assert(size == sizeof *request && request->deadline == deadline && capacity == sizeof next);
        if (!result) memcpy(out, &next, capacity);
        break;
    }
    case PACHA_IPC_NOTIFY:
        assert(size == sizeof(uint64_t) && *(const uint64_t *)in == 1);
        break;
    case PACHA_IPC_TAKE:
        assert(((const struct pacha_take *)in)->mask == 1);
        *(uint64_t *)out = 1;
        break;
    default: assert(0);
    }
    return result;
}

int main(void)
{
    struct ph_ipc ipc = {0};
    assert(ph_ipc_init(&ipc, -1, 7) == -EINVAL);
    info.type = PACHA_MEMORY;
    assert(ph_ipc_init(&ipc, 0, 7) == -ENOTSOCK);
    info.type = PACHA_ENDPOINT;
    info.rights &= ~PACHA_R_SEND;
    assert(ph_ipc_init(&ipc, 0, 7) == -EACCES);
    info.rights = PH_IPC_CHANNEL_RIGHTS;
    assert(!ph_ipc_init(&ipc, 0, 7));
    assert(ph_ipc_init(&ipc, 2, 8) == -EBUSY);
    struct ph_ipc_packet send = {.operation = 3, .generation = 7, .correlation = 42,
        .value = 1024, .fd_count = 1, .fds = {{1, PACHA_R_READ}}}, receive = {0};
    result = PACHA_DENIED;
    assert(ph_ipc_send(&ipc, &send) == -EACCES && send.fds[0].fd == 1);
    result = PACHA_TIMEOUT;
    deadline = 90001;
    assert(ph_ipc_receive_wait(&ipc, 7, &receive, deadline) == -EAGAIN);
    deadline = result = 0;
    assert(!ph_ipc_send(&ipc, &send));
    assert(!ph_ipc_receive(&ipc, 7, &receive));
    assert(receive.operation == 3 && receive.value == 1024 && receive.correlation == 42);
    assert(receive.fd_count == 1 && receive.fds[0].rights == PACHA_R_READ);
    assert(ph_ipc_receive(&ipc, 7, &receive) == -EBUSY);
    assert(!ph_ipc_packet_release(&receive) && closed[1] == 1);
    assert(!ph_ipc_notify(&(struct ph_ipc_notice){0}));
    assert(!ph_ipc_notify_consume(0));
    result = PACHA_AGAIN;
    assert(ph_ipc_notify_consume(0) == -EAGAIN);
    result = 0;
    assert(!ph_ipc_destroy(&ipc, 7) && closed[0] == 1);
    assert(ph_ipc_init(&ipc, 2, 7) == -ESTALE);
    assert(!ph_ipc_init(&ipc, 2, 8));
    next.message.fd[0] = 0;
    assert(ph_ipc_receive(&ipc, 8, &receive) == -ESTALE && closed[0] == 2);
    assert(!ph_ipc_destroy(&ipc, 8) && closed[2] == 1);

    /* 不正なCALLの返信権と添付FDを別々に回収し、失敗分だけ再試行する。 */
    assert(!ph_ipc_init(&ipc, 3, 9));
    send.generation = 9;
    assert(!ph_ipc_send(&ipc, &send));
    next.reply = 4;
    fail_close = 1;
    assert(ph_ipc_receive(&ipc, 9, &receive) == -EBADF);
    assert(!ipc.admitted && closed[4] == 1 && closed[1] == 2);
    fail_close = -1;
    assert(!ph_ipc_destroy(&ipc, 9) && closed[1] == 3 && closed[4] == 1);
    assert(!ph_ipc_destroy(&ipc, 9) && closed[3] == 1);
    puts("kobox2 IPC: PASS");
}
