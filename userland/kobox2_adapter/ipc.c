/* SPDX-License-Identifier: MIT */
#include "ipc.h"
#include "../../abi/include/pacha/invoke.h"
#include <errno.h>
#include <string.h>

/* 共有キューにはFD番号を書かない。4語の管理メッセージと権限の転送は一緒に確定する。 */
struct header { uint64_t operation, generation, correlation, value; };
_Static_assert(sizeof(struct header) <= PACHA_IPC_BYTES, "Management message too large");

static int status(int result)
{
    switch (result) {
    case PACHA_OK: return 0;
    case PACHA_BAD_FD: return -EBADF;
    case PACHA_DENIED: return -EACCES;
    case PACHA_INVALID: return -EINVAL;
    case PACHA_AGAIN:
    case PACHA_TIMEOUT: return -EAGAIN;
    case PACHA_CANCELLED: return -ECANCELED;
    case PACHA_CLOSED: return -EPIPE;
    case PACHA_NO_MEMORY: return -ENOMEM;
    case PACHA_QUOTA: return -ENOSPC;
    case PACHA_LIMIT: return -EMSGSIZE;
    default: return -EIO;
    }
}

static int admitted(const struct ph_ipc *ipc, uint64_t generation)
{
    if (!ipc || !generation) return -EINVAL;
    if (generation != ipc->generation) return -ESTALE;
    return ipc->admitted ? 0 : -ESHUTDOWN;
}

int ph_ipc_pair(int pair[2])
{
    struct pacha_pair_create create = {
        {{PACHA_NO_FD, 0, PH_IPC_CHANNEL_RIGHTS}, 4}, PH_IPC_CHANNEL_RIGHTS,
    };
    struct pacha_pair result;
    int rc = pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, PACHA_NO_FD,
                          &create, sizeof create, &result, sizeof result);
    if (rc) return status(rc);
    pair[0] = result.first;
    pair[1] = result.second;
    return 0;
}

int ph_ipc_init(struct ph_ipc *ipc, int fd, uint64_t generation)
{
    if (!ipc || fd < 0 || !generation) return -EINVAL;
    if (ipc->owned || ipc->rejected.fd_count || (ipc->generation && ipc->rejected_reply >= 0)) return -EBUSY;
    if (generation <= ipc->generation) return -ESTALE;
    struct pacha_fd_info info;
    int rc = pacha_invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, fd, NULL, 0, &info, sizeof info);
    if (rc) return status(rc);
    if (info.type != PACHA_ENDPOINT) return -ENOTSOCK;
    if ((info.rights & PH_IPC_CHANNEL_RIGHTS) != PH_IPC_CHANNEL_RIGHTS) return -EACCES;
    *ipc = (struct ph_ipc){.generation = generation, .fd = fd, .admitted = 1, .owned = 1, .rejected_reply = -1};
    return 0;
}

int ph_ipc_send(struct ph_ipc *ipc, const struct ph_ipc_packet *packet)
{
    if (!packet || !packet->operation || packet->fd_count > PACHA_IPC_FDS) return -EINVAL;
    int error = admitted(ipc, packet->generation);
    if (error) return error;
    struct header h = {packet->operation, packet->generation, packet->correlation, packet->value};
    struct pacha_message msg = {.size = sizeof h, .count = packet->fd_count};
    memcpy(msg.data, &h, sizeof h);
    for (size_t i = 0; i < packet->fd_count; ++i) {
        if (packet->fds[i].fd > INT32_MAX) return -EINVAL;
        msg.fd[i] = packet->fds[i].fd;
        msg.rights[i] = packet->fds[i].rights;
    }
    return status(pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_SEND, ipc->fd, &msg, sizeof msg, NULL, 0));
}

/* 送受信の途中で表を拡張しない。起動元と受信側でそれぞれ必要な空き枠を確保する。 */
int ph_reserve_fds(size_t count)
{
    struct pacha_value requested = {0};
    struct pacha_table_info info;
    int rc = pacha_invoke(PACHA_SYS_FD, PACHA_FD_TABLE, PACHA_NO_FD,
                          &requested, sizeof requested, &info, sizeof info);
    if (rc || count <= info.free) return status(rc);
    if (count > INT32_MAX - info.capacity) return -EMFILE;
    requested.value = info.capacity + count - info.free;
    return status(pacha_invoke(PACHA_SYS_FD, PACHA_FD_TABLE, PACHA_NO_FD,
                               &requested, sizeof requested, &info, sizeof info));
}

int ph_ipc_now(uint64_t *ns)
{
    if (!ns) return -EINVAL;
    struct pacha_value clock = {PACHA_MONOTONIC};
    struct pacha_time now;
    int rc = pacha_invoke(PACHA_SYS_TIME, PACHA_TIME_READ, PACHA_NO_FD,
                          &clock, sizeof clock, &now, sizeof now);
    if (!rc) *ns = now.ns;
    return status(rc);
}

int ph_ipc_notify(const struct ph_ipc_notice *notice)
{
    if (!notice || notice->fd < 0) return -EINVAL;
    uint64_t bit = 1;
    return status(pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_NOTIFY, notice->fd, &bit, sizeof bit, NULL, 0));
}

int ph_ipc_notify_consume(int fd)
{
    if (fd < 0) return -EINVAL;
    struct pacha_take take = {.mask = 1};
    uint64_t bits;
    return status(pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, fd, &take, sizeof take, &bits, sizeof bits));
}

int ph_ipc_notify_wait(int fd, uint64_t deadline)
{
    if (fd < 0) return -EINVAL;
    struct pacha_take take = {.mask = 1, .deadline = deadline};
    uint64_t bits;
    int rc;
    do {
        rc = pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, fd, &take, sizeof take, &bits, sizeof bits);
    } while (rc == PACHA_CANCELLED);
    return status(rc);
}

static int close_fd(int fd)
{
    return status(pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0));
}

int ph_ipc_notice_open(void)
{
    struct pacha_alloc create = {{PACHA_NO_FD, 0, PACHA_R_SEND | PACHA_R_WAIT}, 1};
    int fd = pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, PACHA_NO_FD,
                          &create, sizeof create, NULL, 0);
    return fd < 0 ? status(fd) : fd;
}

int ph_ipc_notice_close(int fd)
{
    return close_fd(fd);
}

int ph_ipc_packet_release(struct ph_ipc_packet *packet)
{
    if (!packet || packet->fd_count > PACHA_IPC_FDS) return -EINVAL;
    int error = 0;
    for (size_t i = 0; i < packet->fd_count; ++i) {
        uint64_t fd = packet->fds[i].fd;
        if (fd == PH_IPC_NO_FD) continue;
        int rc = fd > INT32_MAX ? -EINVAL : close_fd(fd);
        if (rc) {
            if (!error) error = rc;
            continue;
        }
        for (size_t j = i; j < packet->fd_count; ++j)
            if (packet->fds[j].fd == fd) packet->fds[j].fd = PH_IPC_NO_FD;
    }
    if (!error) *packet = (struct ph_ipc_packet){0};
    return error;
}

int ph_ipc_receive_wait(struct ph_ipc *ipc, uint64_t generation,
                        struct ph_ipc_packet *out, uint64_t deadline)
{
    int error = admitted(ipc, generation);
    if (error) return error;
    if (!out || out == &ipc->rejected) return -EINVAL;
    if (out->fd_count) return -EBUSY;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, deadline};
    struct pacha_delivery delivery;
    int rc = pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, ipc->fd,
                          &limit, sizeof limit, &delivery, sizeof delivery);
    if (rc) return status(rc);

    /* 検査に失敗しても受領済みのFDを全て回収する。管理端点はCALLを受け付けない。 */
    struct ph_ipc_packet *packet = &ipc->rejected;
    const struct pacha_message *msg = &delivery.message;
    packet->fd_count = msg->count;
    for (size_t i = 0; i < msg->count; ++i)
        packet->fds[i] = (struct ph_ipc_fd){msg->fd[i], msg->rights[i]};
    struct header h;
    memcpy(&h, msg->data, sizeof h);
    if (delivery.reply >= 0 || msg->size != sizeof h || !h.operation || h.generation != generation) {
        ipc->admitted = 0;
        if (delivery.reply >= 0) {
            error = close_fd(delivery.reply);
            if (error) ipc->rejected_reply = delivery.reply;
        }
        int cleanup = ph_ipc_packet_release(packet);
        if (error || cleanup) return error ? error : cleanup;
        return msg->size == sizeof h && h.generation != generation ? -ESTALE : -EPROTO;
    }
    packet->operation = h.operation;
    packet->generation = h.generation;
    packet->correlation = h.correlation;
    packet->value = h.value;
    *out = *packet;
    *packet = (struct ph_ipc_packet){0};
    return 0;
}

int ph_ipc_receive(struct ph_ipc *ipc, uint64_t generation, struct ph_ipc_packet *out)
{
    return ph_ipc_receive_wait(ipc, generation, out, 0);
}

int ph_ipc_revoke(struct ph_ipc *ipc, uint64_t generation)
{
    if (!ipc || !generation) return -EINVAL;
    if (ipc->generation != generation) return -ESTALE;
    ipc->admitted = 0;
    return 0;
}

int ph_ipc_destroy(struct ph_ipc *ipc, uint64_t generation)
{
    int error = ph_ipc_revoke(ipc, generation);
    if (error) return error;
    error = ph_ipc_packet_release(&ipc->rejected);
    if (ipc->rejected_reply >= 0) {
        int rc = close_fd(ipc->rejected_reply);
        if (!rc) ipc->rejected_reply = -1;
        if (!error) error = rc;
    }
    if (ipc->owned) {
        int rc = close_fd(ipc->fd);
        if (!rc) {
            ipc->owned = 0;
            ipc->fd = -1;
        }
        if (!error) error = rc;
    }
    return error;
}

/* wait.onceは成立した条件の件数だけを返す。起床後の消費対象は呼出側が再確認する。 */
int ph_ipc_wait(const int *fds, size_t count, unsigned writable, unsigned readable, uint64_t deadline)
{
    if (!count || count > PACHA_BATCH) return -EINVAL;
    struct pacha_watch watches[PACHA_BATCH];
    for (size_t i = 0; i < count; ++i) {
        unsigned bit = 1u << i;
        watches[i] = (struct pacha_watch){
            fds[i], PACHA_PEER_CLOSED | (readable & bit ? PACHA_READABLE : 0) |
                                          (writable & bit ? PACHA_WRITABLE : 0)
        };
    }
    struct pacha_once wait = {{(uintptr_t)watches, count}, deadline};
    int rc;
    do {
        rc = pacha_invoke(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, PACHA_NO_FD,
                          &wait, sizeof wait, NULL, 0);
    } while (rc == PACHA_CANCELLED);
    if (rc == PACHA_AGAIN || rc == PACHA_TIMEOUT) return 0;
    return rc < 0 ? status(rc) : rc;
}

int ph_wait_set_open(void)
{
    struct pacha_create create = {PACHA_NO_FD, 0, PACHA_R_CONTROL | PACHA_R_WAIT};
    int rc = pacha_invoke(PACHA_SYS_WAIT, PACHA_WAIT_BIND, PACHA_NO_FD,
                          &create, sizeof create, NULL, 0);
    return rc < 0 ? status(rc) : rc;
}

int ph_wait_set_close(int set)
{
    return set < 0 ? 0 : close_fd(set);
}

int ph_wait_set_control(int set, uint32_t op, int fd, uint32_t conditions, uint64_t cookie)
{
    struct pacha_watch_control ctrl = {
        .operation = op, .fd = fd, .conditions = conditions, .cookie = cookie,
    };
    int rc = pacha_invoke(PACHA_SYS_WAIT, PACHA_WAIT_CONTROL, set,
                          &ctrl, sizeof ctrl, NULL, 0);
    return rc < 0 ? status(rc) : 0;
}

int ph_wait_set_next(int set, struct ph_wait_event *events, size_t max_events, uint64_t deadline)
{
    if (!events || !max_events || max_events > PACHA_BATCH) return -EINVAL;
    _Static_assert(sizeof(struct ph_wait_event) == sizeof(struct pacha_event), "wait event size");
    struct pacha_value arg = {deadline};
    int rc;
    do {
        rc = pacha_invoke(PACHA_SYS_WAIT, PACHA_WAIT_NEXT, set,
                          &arg, sizeof arg, events, max_events * sizeof *events);
    } while (rc == PACHA_CANCELLED);
    if (rc == PACHA_AGAIN || rc == PACHA_TIMEOUT) return 0;
    return rc < 0 ? status(rc) : rc;
}

/* 圧力通知と輝度制御は専用端点を使う。FDや返信権を通常の通知として受領しない。 */
int ph_ipc_words(int fd, const uint64_t request[4], uint64_t reply[4], uint64_t deadline)
{
    if (!request && !reply) return -EINVAL;
    struct pacha_call call = {.receive = {4 * sizeof(uint64_t), 0, deadline}};
    if (request) {
        call.message.size = sizeof(uint64_t) * 4;
        memcpy(call.message.data, request, call.message.size);
    }
    if (!reply)
        return status(pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_SEND, fd,
                                   &call.message, sizeof call.message, NULL, 0));
    struct pacha_delivery out;
    int rc = request ?
        pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_CALL, fd, &call, sizeof call, &out, sizeof out) :
        pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, fd, &call.receive, sizeof call.receive,
                     &out, sizeof out);
    if (rc) return status(rc);
    if (out.reply >= 0) {
        int closed = close_fd(out.reply);
        return closed ? closed : -EPROTO;
    }
    if (out.message.size != sizeof(uint64_t) * 4) return -EPROTO;
    memcpy(reply, out.message.data, out.message.size);
    return 0;
}
