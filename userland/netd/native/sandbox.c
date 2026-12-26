/* SPDX-License-Identifier: MIT */
#include "../include/netd/socket.h"
#include "../../sessiond/include/policy.h"
#include <errno.h>
#include <pacha/capsule.h>

/* 起動時に渡された名前空間だけを利用する。IPC のたびに送信元が
 * 渡した資格情報を保持し、代理サーバー自身の権限で通信しない。 */
static int forward(struct ipc_inbox *in)
{
    struct ipc_inbox out = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct net_reply), 1, PACHA_FOREVER};
    int error = ipc_call(POLICY_INPUT, &in->delivery.message, limit, &out);
    if (error) {
        struct net_reply failure = {.result = -ENETDOWN};
        struct pacha_message response;
        ipc_message(&response, &failure, sizeof failure);
        ipc_reply(in, &response);
    } else {
        ipc_reply(in, &out.delivery.message);
    }
    ipc_release(&out);
    return error;
}

int main(void)
{
    if (capsule_ready()) {
        return 1;
    }
    for (;;) {
        struct pacha_receive limit = {sizeof(struct net_request), 2, PACHA_FOREVER};
        struct ipc_inbox in = IPC_INBOX_INIT;
        int error = ipc_receive(POLICY_OUTPUT, limit, &in);
        if (error) {
            return error != PACHA_CLOSED;
        }
        if (in.delivery.reply >= 0) {
            error = forward(&in);
        }
        ipc_release(&in);
        if (error == PACHA_CLOSED) {
            return 1;
        }
    }
}
