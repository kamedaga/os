#ifndef SESSIOND_CLIENT_H
#define SESSIOND_CLIENT_H
#include "session.h"
#include <pacha/channel.h>
#include <string.h>

/* fdは借用する。通信エラーと管理サービスが返したstatusを分けて扱う。
 * 期限切れのCREATEを自動再送すると二重に起動し得る。 */
static inline int session_call_with_input(int fd, int input, int files, const struct session_request *request,
                               uint64_t deadline, struct session_response *response)
{
    if (!request || !response || (input < 0) != (files < 0)) return PACHA_INVALID;
    if (input >= 0 && request->operation != SESSION_CREATE && request->operation != SESSION_START) return PACHA_INVALID;
    struct pacha_message message;
    int error = ipc_message(&message, request, sizeof *request);
    if (!error && input >= 0)
        error = ipc_attach(&message, input, (request->terminal ? PACHA_R_CALL : PACHA_R_READ | PACHA_R_WAIT) | PACHA_R_TRANSFER);
    if (!error && files >= 0)
        error = ipc_attach(&message, files, PACHA_R_CALL | PACHA_R_TRANSFER);
    if (error) return error;
    struct pacha_receive limit = {sizeof *response, 0, deadline};
    struct ipc_inbox box = IPC_INBOX_INIT;
    error = ipc_call(fd, &message, limit, &box);
    if (!error && box.delivery.message.size != sizeof *response) error = PACHA_INVALID;
    if (!error) memcpy(response, box.delivery.message.data, sizeof *response);
    ipc_release(&box);
    return error;
}

static inline int session_call(int fd, const struct session_request *request,
                               uint64_t deadline, struct session_response *response)
{
    return session_call_with_input(fd, -1, -1, request, deadline, response);
}

/* 準備済みのサービスへの呼出端だけを受け取る。環境の管理FDは移さない。 */
static inline int session_prepare(int fd, const char *profile, uint64_t deadline,
                                  struct session_response *response)
{
    struct session_request request = {.operation = SESSION_PREPARE};
    if (!profile || !response || strlen(profile) >= sizeof request.profile) return PACHA_INVALID;
    strcpy(request.profile, profile);
    struct pacha_message message;
    int rc = ipc_message(&message, &request, sizeof request);
    struct pacha_receive limit = {sizeof *response, 1, deadline};
    struct ipc_inbox box = IPC_INBOX_INIT;
    if (!rc) rc = ipc_call(fd, &message, limit, &box);
    if (rc) return rc;
    const struct pacha_message *reply = &box.delivery.message;
    rc = PACHA_INVALID;
    if (reply->size == sizeof *response) {
        memcpy(response, reply->data, sizeof *response);
        if (response->status < 0) rc = response->status;
        else if (!response->status && response->id && response->state == SESSION_PREPARED &&
                 reply->count == 1 && reply->rights[0] == PACHA_R_CALL)
            rc = ipc_detach(&box, 0);
    }
    ipc_release(&box);
    return rc;
}
#endif
