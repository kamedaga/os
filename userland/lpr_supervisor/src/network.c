#include "session_credentials.h"
#include "../../netd/include/netd/socket.h"
#include <errno.h>
#include <string.h>

/* 要求側が添付できるのは送受信窓一つだけ。名前空間の作成と委譲は
 * sessiond の入口に残し、Linux プロセスには公開しない。 */
void network_forward(bool enabled, const struct credentials *caller, struct ipc_inbox *in)
{
    const struct pacha_message *message = &in->delivery.message;
    struct net_reply failure = {.result = -EINVAL};
    struct ipc_inbox out = IPC_INBOX_INIT;
    struct net_request query;
    struct pacha_message response;

    if (!enabled) {
        failure.result = -ENETDOWN;
        goto reject;
    }
    if (message->size != sizeof query) {
        goto reject;
    }
    memcpy(&query, message->data, sizeof query);
    if (query.method == NET_RESOLVER) {
        if (message->count) {
            goto reject;
        }
    } else if (query.method != NET_SOCKET || message->count != 1 ||
               message->rights[0] != NET_MEMORY) {
        goto reject;
    }

    struct pacha_message request = *message;
    ipc_attach(&request, caller->snapshot->memory, PACHA_R_READ | PACHA_R_TRANSFER);
    struct pacha_receive limit = {sizeof(struct net_reply), 1, PACHA_FOREVER};
    int error = ipc_call(LPRS_NETWORK, &request, limit, &out);
    if (error || out.delivery.message.size != sizeof(struct net_reply)) {
        failure.result = -ENETDOWN;
        goto reject;
    }

    ipc_reply(in, &out.delivery.message);
    ipc_release(&out);
    return;

reject:
    ipc_message(&response, &failure, sizeof failure);
    ipc_reply(in, &response);
    ipc_release(&out);
}
