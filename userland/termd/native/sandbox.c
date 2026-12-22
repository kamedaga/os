#include "../include/termd/delegate.h"
#include "../include/termd/client_native.h"
#include <pacha/capsule.h>
#include "../../sessiond/include/policy.h"

/* 発行総数で制限する。カウントを戻すためのPTY寿命の追跡は行わない。 */
static int open_one(struct ipc_inbox *in, unsigned *remaining)
{
    struct term_reply reply = {.result = -EINVAL};
    const struct pacha_message *msg = &in->delivery.message;
    struct term_request req;
    uint64_t delegate = 0;
    int pair[2] = {-1, -1};
    if (!msg->count && msg->size == sizeof req) {
        memcpy(&req, msg->data, sizeof req);
        if (req.operation == TERM_OPEN) {
            if (req.command == TERM_DELEGATE_MASTER) delegate = PACHA_R_TRANSFER;
            req = (struct term_request){.operation = TERM_OPEN, .command = TERM_DELEGATE_MASTER};
            reply.result = *remaining ? term_exchange(POLICY_INPUT, &req, &reply, pair) : -ENOSPC;
            if (!reply.result) --*remaining;
        }
    }
    struct pacha_message response;
    ipc_message(&response, &reply, sizeof reply);
    if (!reply.result) {
        ipc_attach(&response, pair[0], PACHA_R_CALL | PACHA_R_WAIT | delegate);
        ipc_attach(&response, pair[1], PACHA_R_CALL | PACHA_R_TRANSFER);
    }
    int rc = ipc_reply(in, &response);
    for (int i = 0; i < 2; i++) if (pair[i] >= 0) pacha_sys_fd_close(pair[i]);
    return rc;
}

int main(void)
{
    unsigned remaining = *(const unsigned *)POLICY_ADDRESS;
    if (!remaining || capsule_ready()) return 1;
    for (;;) {
        struct ipc_inbox in = IPC_INBOX_INIT;
        struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, PACHA_FOREVER};
        int rc = ipc_receive(POLICY_OUTPUT, limit, &in);
        if (rc) return rc != PACHA_CLOSED;
        if (in.delivery.reply >= 0) open_one(&in, &remaining);
        ipc_release(&in);
    }
}
