/* SPDX-License-Identifier: MIT */
#include "input_bridge.h"

#include <pacha/ipc.h>
#include <pacha/syscall.h>
#include <errno.h>
#include <string.h>

static int wait_reply(struct usbd_input_bridge *bridge, struct ph_ipc *ipc,
    pacha_fd_t process_fd, uint64_t operation,
    uint64_t correlation) {
    for (;;) {
        struct ph_ipc_packet reply = {0};
        int result = ph_ipc_receive(ipc, ipc->generation, &reply);
        if (result == -EAGAIN) {
            struct pacha_pollfd events[3] = {
                {.fd = ipc->fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
                {.fd = process_fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
            };
            if (bridge->dispatch)
                events[2] = (struct pacha_pollfd){.fd = bridge->service_fd,
                    .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
            long waited = pacha_fd_wait_many(events, bridge->dispatch ? 3 : 2, PACHA_FD_WAIT_FOREVER);
            if (waited <= 0 || events[1].revents ||
                ((events[0].revents | events[2].revents) & PACHA_FD_EVENT_HANGUP))
                return -EPIPE;
            if (events[2].revents & PACHA_FD_EVENT_READABLE) {
                int serviced = bridge->dispatch(bridge->dispatch_context);
                if (serviced) return serviced;
            }
            continue;
        }
        if (result) return result;
        result = reply.operation == operation &&
            reply.generation == ipc->generation &&
            reply.correlation == correlation ?
            (int)(int64_t)reply.value : -EPROTO;
        /* Only ATTACH may confer a doorbell. Take ownership after checking
         * the actual capability, never a peer-supplied descriptor number. */
        if (!result && operation == PH_USB_INPUT_ATTACH) {
            struct pacha_fd_info info = {0};
            const uint64_t rights = PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_WAIT |
                PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_INSPECT;
            if (reply.fd_count != 1 || bridge->event_fd >= 16 ||
                pacha_syscall2(PACHA_FD_SYSCALL_GET_INFO,
                    reply.fds[0].fd, (uintptr_t)&info) ||
                info.kind != PACHA_FD_KIND_EVENT ||
                !(info.flags & PACHA_FD_FLAG_NONBLOCK) ||
                (info.rights & rights) != rights ||
                (info.rights & PACHA_FD_RIGHT_WRITE)) result = -EPROTO;
            else {
                bridge->event_fd = (pacha_fd_t)reply.fds[0].fd;
                reply.fds[0].fd = PH_IPC_NO_FD;
            }
        } else if (reply.fd_count) result = -EPROTO;
        int closed = ph_ipc_packet_release(&reply);
        return closed ? closed : result;
    }
}

static int request(struct usbd_input_bridge *bridge, struct ph_ipc *ipc,
    pacha_fd_t process_fd, uint64_t operation, pacha_fd_t attach_fd) {
    if (!bridge || !bridge->shared || !ipc ||
        bridge->generation != ipc->generation || process_fd < 16)
        return -EINVAL;
    uint64_t correlation = ++bridge->next_correlation;
    if (!correlation) return -EOVERFLOW;
    struct ph_ipc_packet packet = {.operation = operation,
        .generation = bridge->generation, .correlation = correlation,
        .value = attach_fd >= 16 ? PH_USB_INPUT_SHARED_BYTES : 0};
    if (attach_fd >= 16) {
        packet.fd_count = 1;
        packet.fds[0] = (struct pacha_ipc_fd){.fd = (uint64_t)attach_fd,
            .rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
                PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE,
            .flags = PACHA_FD_FLAG_CLOEXEC};
    }
    int result = ph_ipc_send(ipc, &packet);
    if (result) return result;
    result = wait_reply(bridge, ipc, process_fd, operation, correlation);
    if (result) return result;
    if (bridge->shared->magic != PH_USB_INPUT_SHARED_MAGIC ||
        bridge->shared->generation != bridge->generation ||
        bridge->shared->operation != operation)
        return -EPROTO;
    return bridge->shared->status;
}

int usbd_input_bridge_open(struct usbd_input_bridge *bridge,
    struct ph_ipc *ipc, pacha_fd_t process_fd, uint64_t generation) {
    if (!bridge || bridge->shared || !ipc || !generation ||
        generation != ipc->generation) return -EINVAL;
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE;
    pacha_fd_t fd = pacha_vmo_create(PH_USB_INPUT_SHARED_BYTES, rights, 0);
    if (fd < 16) return fd < 0 ? fd : -ENOMEM;
    void *mapped = pacha_mmap(fd, PH_USB_INPUT_SHARED_BYTES,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (!mapped) {
        (void)pacha_fd_close(fd);
        return -ENOMEM;
    }
    memset(mapped, 0, PH_USB_INPUT_SHARED_BYTES);
    bridge->vmo_fd = fd;
    bridge->shared = mapped;
    bridge->generation = generation;
    bridge->shared->magic = PH_USB_INPUT_SHARED_MAGIC;
    bridge->shared->generation = generation;
    int result = request(bridge, ipc, process_fd, PH_USB_INPUT_ATTACH, fd);
    if (result) (void)usbd_input_bridge_close(bridge);
    return result;
}

int usbd_input_bridge_snapshot(struct usbd_input_bridge *bridge,
    struct ph_ipc *ipc, pacha_fd_t process_fd,
    const struct kobox_linux_input_device_info **devices,
    size_t *count, uint64_t *next_sequence) {
    if (!devices || !count || !next_sequence) return -EINVAL;
    int result = request(bridge, ipc, process_fd, PH_USB_INPUT_SNAPSHOT, -1);
    if (result) return result;
    size_t capacity = (PH_USB_INPUT_SHARED_BYTES -
        offsetof(struct ph_usb_input_shared, payload)) /
        sizeof(struct kobox_linux_input_device_info);
    if (bridge->shared->count > capacity) return -EPROTO;
    *devices = (const void *)bridge->shared->payload;
    *count = bridge->shared->count;
    *next_sequence = bridge->shared->sequence;
    return 0;
}

int usbd_input_bridge_read(struct usbd_input_bridge *bridge,
    struct ph_ipc *ipc, pacha_fd_t process_fd,
    const struct kobox_linux_input_record **records,
    size_t *count, uint64_t *overwritten) {
    if (!records || !count || !overwritten) return -EINVAL;
    int result = request(bridge, ipc, process_fd, PH_USB_INPUT_READ, -1);
    if (result) return result;
    if (bridge->shared->count > PH_USB_INPUT_READ_MAX) return -EPROTO;
    *records = (const void *)bridge->shared->payload;
    *count = bridge->shared->count;
    *overwritten = bridge->shared->overwritten;
    return 0;
}

int usbd_input_bridge_close(struct usbd_input_bridge *bridge) {
    if (!bridge) return -EINVAL;
    int result = 0;
    if (bridge->shared)
        result = pacha_munmap(bridge->shared, PH_USB_INPUT_SHARED_BYTES);
    if (bridge->vmo_fd >= 16) {
        int closed = pacha_fd_close(bridge->vmo_fd);
        if (!result) result = closed;
    }
    if (bridge->event_fd >= 16) {
        int closed = pacha_fd_close(bridge->event_fd);
        if (!result) result = closed;
    }
    *bridge = (struct usbd_input_bridge){0};
    return result;
}
