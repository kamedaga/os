/* SPDX-License-Identifier: MIT */
#include "bootstrap.h"
#include "../../abi/include/pacha/invoke.h"
#include <errno.h>

#define PH_BOOTSTRAP_METADATA_LIMIT (16u * 1024u * 1024u)
#define PH_BOOTSTRAP_ARTIFACT_LIMIT (128u * 1024u * 1024u)

static int counts_valid(size_t artifacts, size_t resources) {
    return artifacts && artifacts <= PH_BOOTSTRAP_MAX_ARTIFACTS &&
        resources <= PH_BOOTSTRAP_MAX_RESOURCES;
}

static int item_size_valid(size_t index, size_t artifacts, uint64_t size) {
    if (index >= 2 + artifacts) return size == 0;
    const uint64_t limit = index < 2 ? PH_BOOTSTRAP_METADATA_LIMIT : PH_BOOTSTRAP_ARTIFACT_LIMIT;
    return size && size <= limit;
}

static int endpoint_ready(const struct ph_ipc *ipc, uint64_t generation) {
    if (!ipc || !generation) return -EINVAL;
    if (ipc->generation != generation) return -ESTALE;
    return ipc->admitted ? 0 : -ESHUTDOWN;
}

int ph_bootstrap_sender_init(struct ph_bootstrap_sender *sender, uint64_t generation,
    const struct ph_bootstrap_item *items, size_t artifact_count, size_t resource_count) {
    if (!sender || sender->generation || !generation || !items ||
        !counts_valid(artifact_count, resource_count)) return -EINVAL;
    for (size_t i = 0; i < 2 + artifact_count + resource_count; ++i) {
        const struct ph_ipc_fd *cap = &items[i].capability;
        if (cap->fd > INT32_MAX ||
            !item_size_valid(i, artifact_count, items[i].size)) return -EINVAL;
        if (i < 2 + artifact_count && cap->rights != PH_BOOTSTRAP_BLOB_RIGHTS) return -EACCES;
    }
    *sender = (struct ph_bootstrap_sender){.generation = generation, .items = items,
        .artifact_count = artifact_count, .resource_count = resource_count};
    return 0;
}

int ph_bootstrap_send_next(struct ph_bootstrap_sender *sender, struct ph_ipc *ipc) {
    if (!sender) return -EINVAL;
    int result = endpoint_ready(ipc, sender->generation);
    if (result) return result;
    if (sender->finished) return -EALREADY;
    const size_t count = 2 + sender->artifact_count + sender->resource_count;
    struct ph_ipc_packet packet = {.generation = sender->generation,
        .correlation = sender->next, .operation = PH_BOOTSTRAP_FINISH};
    if (sender->next < count) {
        const struct ph_bootstrap_item *item = &sender->items[sender->next];
        packet.operation = sender->next < 2 + sender->artifact_count ?
            PH_BOOTSTRAP_BLOB : PH_BOOTSTRAP_RESOURCE;
        packet.value = item->size;
        packet.fd_count = 1;
        packet.fds[0] = item->capability;
    }
    result = ph_ipc_send(ipc, &packet);
    if (!result) {
        if (sender->next == count) sender->finished = 1;
        else ++sender->next;
    }
    return result;
}

int ph_bootstrap_receiver_init(struct ph_bootstrap_receiver *receiver, uint64_t generation,
    size_t artifact_count, size_t resource_count) {
    if (!receiver || receiver->generation || !generation ||
        !counts_valid(artifact_count, resource_count)) return -EINVAL;
    *receiver = (struct ph_bootstrap_receiver){.generation = generation,
        .artifact_count = artifact_count, .resource_count = resource_count};
    return 0;
}

int ph_bootstrap_release(struct ph_bootstrap_receiver *receiver) {
    if (!receiver) return -EINVAL;
    if (receiver->generation && !receiver->complete && !receiver->failed) return -EBUSY;
    if (receiver->generation) {
        receiver->complete = 0;
        receiver->failed = 1;
    }
    int result = ph_ipc_packet_release(&receiver->pending);
    for (size_t i = 0; i < receiver->received; ++i) {
        struct ph_bootstrap_item *item = &receiver->items[i];
        if (item->capability.fd == PH_IPC_NO_FD) continue;
        int closed = pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, item->capability.fd, NULL, 0, NULL, 0) ? -EBADF : 0;
        if (!closed) item->capability.fd = PH_IPC_NO_FD;
        else if (!result) result = closed;
    }
    if (!result) *receiver = (struct ph_bootstrap_receiver){0};
    return result;
}

int ph_bootstrap_abort(struct ph_bootstrap_receiver *receiver, struct ph_ipc *ipc) {
    if (!receiver || !receiver->generation) return -EINVAL;
    int result = ph_ipc_revoke(ipc, receiver->generation);
    if (result) return result;
    receiver->failed = 1;
    receiver->complete = 0;
    return ph_bootstrap_release(receiver);
}

static int reject_message(struct ph_bootstrap_receiver *receiver, struct ph_ipc *ipc,
    int error) {
    int cleanup = ph_bootstrap_abort(receiver, ipc);
    return cleanup ? cleanup : error;
}

static int validate_blob(const struct ph_ipc_packet *packet) {
    const struct ph_ipc_fd *cap = &packet->fds[0];
    struct pacha_fd_info info = {0};
    if (cap->rights != PH_BOOTSTRAP_BLOB_RIGHTS) return -EACCES;
    if (pacha_invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, cap->fd, NULL, 0, &info, sizeof info))
        return -EBADF;
    if (info.type != PACHA_MEMORY || info.rights != cap->rights) return -EACCES;
    /* 長さは実際に読み取り専用で写像するときにカーネルが検査する。 */
    return 0;
}

int ph_bootstrap_receive_next(struct ph_bootstrap_receiver *receiver, struct ph_ipc *ipc) {
    if (!receiver) return -EINVAL;
    int result = endpoint_ready(ipc, receiver->generation);
    if (result) return result;
    if (receiver->complete) return -EALREADY;
    if (receiver->failed) return -ESHUTDOWN;
    struct ph_ipc_packet *packet = &receiver->pending;
    result = ph_ipc_receive(ipc, receiver->generation, packet);
    if ((result == -EAGAIN || result == -ENOMEM) && ipc->admitted) return result;
    if (result) return reject_message(receiver, ipc, result);
    const size_t index = receiver->received;
    const size_t count = 2 + receiver->artifact_count + receiver->resource_count;
    if (packet->correlation != index) return reject_message(receiver, ipc, -EPROTO);
    if (index == count) {
        if (packet->operation != PH_BOOTSTRAP_FINISH || packet->fd_count || packet->value)
            return reject_message(receiver, ipc, -EPROTO);
        receiver->complete = 1;
        *packet = (struct ph_ipc_packet){0};
        return 0;
    }
    const unsigned int operation = index < 2 + receiver->artifact_count ?
        PH_BOOTSTRAP_BLOB : PH_BOOTSTRAP_RESOURCE;
    if (packet->operation != operation || packet->fd_count != 1 ||
        !item_size_valid(index, receiver->artifact_count, packet->value))
        return reject_message(receiver, ipc, -EPROTO);
    if (operation == PH_BOOTSTRAP_BLOB) {
        result = validate_blob(packet);
        if (result) return reject_message(receiver, ipc, result);
    }
    receiver->items[index] = (struct ph_bootstrap_item){
        .capability = packet->fds[0], .size = packet->value};
    ++receiver->received;
    /* Ownership is now in items, not pending. No close at this transition. */
    *packet = (struct ph_ipc_packet){0};
    return 0;
}
