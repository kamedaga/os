#ifndef SESSIOND_CLIENT_H
#define SESSIOND_CLIENT_H
#include "session.h"
#include <pacha/channel.h>
#include <string.h>

/* fdは借用する。通信エラーと管理サービスが返したstatusを分けて扱う。
 * 期限切れのCREATEを自動再送すると二重に起動し得る。 */
static inline int session_call(int fd, const struct session_request *request,
                               uint64_t deadline, struct session_response *response)
{
    if (!request || !response) return PACHA_INVALID;
    struct pacha_message message;
    int error = ipc_message(&message, request, sizeof *request);
    if (error) return error;
    struct pacha_receive limit = {sizeof *response, 0, deadline};
    struct ipc_inbox box = IPC_INBOX_INIT;
    error = ipc_call(fd, &message, limit, &box);
    if (!error && box.delivery.message.size != sizeof *response) error = PACHA_INVALID;
    if (!error) memcpy(response, box.delivery.message.data, sizeof *response);
    ipc_release(&box);
    return error;
}
#endif
