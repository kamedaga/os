#include <pacha/channel.h>

int ipc_message(struct pacha_message *m, const void *data, size_t size)
{
    if (!m || (size && !data)) return PACHA_INVALID;
    if (size > PACHA_IPC_BYTES) return PACHA_LIMIT;
    struct pacha_message value = {.size = size};
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i) value.data[i] = bytes[i];
    *m = value;
    return 0;
}

int ipc_attach(struct pacha_message *m, int fd, uint64_t rights)
{
    if (!m || fd < 0) return PACHA_INVALID;
    if (m->count >= PACHA_IPC_FDS) return PACHA_LIMIT;
    m->fd[m->count] = fd;
    m->rights[m->count++] = rights;
    return 0;
}

int ipc_pair(unsigned capacity, uint64_t first, uint64_t second, struct pacha_pair *out)
{
    struct pacha_pair_create pair = {{{PACHA_NO_FD, 0, first}, capacity}, second};
    return pacha_sys_ipc_pair(pair, out);
}

int ipc_send(int endpoint, const struct pacha_message *message)
{
    return message ? pacha_sys_ipc_send(endpoint, *message) : PACHA_INVALID;
}

int ipc_detach(struct ipc_inbox *box, unsigned index)
{
    if (!box || !box->occupied || index >= box->delivery.message.count) return PACHA_INVALID;
    uint32_t *slot = &box->delivery.message.fd[index];
    if (*slot == UINT32_MAX) return PACHA_BAD_FD;
    int fd = *slot;
    *slot = UINT32_MAX;
    return fd;
}

void ipc_release(struct ipc_inbox *box)
{
    if (!box) return;
    if (box->occupied) {
        for (unsigned i = 0; i < box->delivery.message.count; ++i) {
            int fd = ipc_detach(box, i);
            if (fd >= 0) pacha_sys_fd_close(fd);
        }
        /* 未返信のまま破棄した場合、呼出元の待機はCLOSEDで解除される。 */
        if (box->delivery.reply >= 0) pacha_sys_fd_close(box->delivery.reply);
    }
    *box = (struct ipc_inbox)IPC_INBOX_INIT;
}

static int ready(struct ipc_inbox *box)
{
    if (!box) return PACHA_INVALID;
    if (box->occupied) return PACHA_BUSY;
    box->delivery = (struct pacha_delivery){.reply = PACHA_NO_FD};
    return 0;
}

int ipc_call(int endpoint, const struct pacha_message *request,
             struct pacha_receive limit, struct ipc_inbox *box)
{
    int error = ready(box);
    if (error || !request) return error ? error : PACHA_INVALID;
    struct pacha_call call = {*request, limit};
    error = pacha_sys_ipc_call(endpoint, call, &box->delivery);
    box->occupied = !error;
    return error;
}

int ipc_receive(int endpoint, struct pacha_receive limit, struct ipc_inbox *box)
{
    int error = ready(box);
    if (error) return error;
    error = pacha_sys_ipc_receive(endpoint, limit, &box->delivery);
    box->occupied = !error;
    return error;
}

int ipc_reply(struct ipc_inbox *request, const struct pacha_message *response)
{
    if (!request || !response || !request->occupied || request->delivery.reply < 0)
        return PACHA_INVALID;
    int error = pacha_sys_ipc_reply(request->delivery.reply, *response);
    if (!error) request->delivery.reply = PACHA_NO_FD;
    return error;
}

int ipc_reply_receive(int endpoint, struct ipc_inbox *request,
                      const struct pacha_message *response, struct pacha_receive limit,
                      struct ipc_inbox *next)
{
    if (!request || !response || !request->occupied || request->delivery.reply < 0)
        return PACHA_INVALID;
    int error = ready(next);
    if (error) return error;
    struct pacha_reply_receive args = {{*response, limit}, request->delivery.reply, 0};
    error = pacha_sys_ipc_reply_receive(endpoint, args, &next->delivery);
    /* 受信失敗でも返信済みならFD番号が既に再利用されている可能性がある。 */
    if (next->delivery.flags & PACHA_REPLIED) request->delivery.reply = PACHA_NO_FD;
    next->occupied = !error;
    return error;
}

int ipc_notify(int endpoint, uint64_t bits)
{
    return pacha_sys_ipc_notify(endpoint, (struct pacha_value){bits});
}

int ipc_take(int endpoint, uint64_t mask, uint64_t deadline, uint64_t *bits)
{
    if (!bits) return PACHA_INVALID;
    struct pacha_value value;
    int error = pacha_sys_ipc_take(endpoint, (struct pacha_take){mask, deadline}, &value);
    if (!error) *bits = value.value;
    return error;
}
