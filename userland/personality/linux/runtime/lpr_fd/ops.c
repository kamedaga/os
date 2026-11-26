#include <inputd/event_ring.h>
#include "../lpr_fd/emfile_diag.h"
#include "../lpr_filed_internal.h"
#include "../support/browser_diag.h"
#include "device.h"
#include <unixd/profile.h>
#include "../lpr_common/boot_diagnostic.h"

#define LPR_LINUX_EMSGSIZE 90


static int64_t lpr_ops_filed_close(void *state)
{
    const lpr_filed_backend_t *filed = state;
    const int64_t handle_status = filed->handle != 0 ?
        lpr_filed_close_handle(filed->handle) : 0;
    const int64_t lease_status = filed->lease_fd.raw >= 16 ?
        lpr_close_native_fd_if_open((uint64_t)filed->lease_fd.raw) : 0;
    return handle_status != 0 ? handle_status : lease_status;
}

static int64_t lpr_ops_tty_close(void *state)
{
    lpr_tty_backend_t *tty = state;
    const int transfer_lease =
        (tty->reserved1 & LPR_BACKEND_TRANSFER_LEASE) != 0;
    const int64_t handle_status = !transfer_lease && tty->handle != 0 ?
        lpr_termd_call_handle(TERMD_OP_HANDLE_CLOSE, tty->handle, 0) : 0;
    const int64_t wait_status = tty->wait_fd.raw >= 16 ?
        lpr_close_native_fd_if_open((uint64_t)tty->wait_fd.raw) : 0;
    const int64_t metadata_status = tty->metadata.active ? lpr_ops_filed_close(&tty->metadata) : 0;
    const int64_t lease_status = tty->lease_fd.raw >= 16 ?
        lpr_close_native_fd_if_open((uint64_t)tty->lease_fd.raw) : 0;
    return handle_status != 0 ? handle_status :
        (wait_status != 0 ? wait_status : lease_status != 0 ? lease_status : metadata_status);
}

static int64_t lpr_ops_drm_close(void *state)
{
    const lpr_drm_backend_t *drm = state;
    const int transfer_lease =
        (drm->reserved1 & LPR_BACKEND_TRANSFER_LEASE) != 0;
    const int64_t handle_status = !transfer_lease && drm->handle != 0 ?
        lpr_drm_close_handle(drm->handle) : 0;
    const int64_t wait_status = drm->wait_fd.raw >= 16 ?
        lpr_close_native_fd_if_open((uint64_t)drm->wait_fd.raw) : 0;
    const int64_t lease_status = drm->lease_fd.raw >= 16 ?
        lpr_close_native_fd_if_open((uint64_t)drm->lease_fd.raw) : 0;
    return handle_status != 0 ? handle_status :
        (wait_status != 0 ? wait_status : lease_status);
}

static int64_t lpr_ops_input_close(void *state)
{
    const lpr_input_backend_t *input = state;
    const int64_t status =
        (input->reserved1 & LPR_BACKEND_TRANSFER_LEASE) == 0 && input->handle != 0 ?
            lpr_input_close_handle(input->handle) : 0;
    if (input->wait_fd.raw >= 16) {
        (void)lpr_close_native_fd_if_open((uint64_t)input->wait_fd.raw);
    }
    if (input->lease_fd.raw >= 16)
        (void)lpr_close_native_fd_if_open((uint64_t)input->lease_fd.raw);
    if (input->ring_address) (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, input->ring_address, INPUTD_RING_BYTES);
    if (input->ring_fd.raw >= 16) (void)lpr_close_native_fd_if_open(input->ring_fd.raw);
    return status;
}

static int64_t lpr_ops_pipe_close(void *state)
{
    const lpr_pipe_backend_t *pipe = state;
    if (pipe->native.raw < 0) {
        return 0;
    }
    return lpr_pacha_status_to_errno(lpr_pacha_syscall1(
        PACHAOS_SYSCALL_FD_CLOSE,
        (uint64_t)pipe->native.raw));
}

static int64_t lpr_ops_event_close(void *state)
{
    lpr_event_backend_t *event = state;
    const int was_signalfd =
        event->subtype == LPR_EVENT_BACKEND_SIGNALFD;
    const int was_inotify =
        event->subtype == LPR_EVENT_BACKEND_INOTIFY;
    const uint64_t inotify_mapping = event->counter;
    const uint64_t inotify_mapping_bytes = event->deadline_ns;
    int64_t status = 0;
    if (event->subtype == LPR_EVENT_BACKEND_EVENTFD)
        status = lpr_event_counter_close(event);
    if (event->wait_fd.raw >= 16) {
        const int64_t wait_status = lpr_close_native_fd_if_open(
            (uint64_t)event->wait_fd.raw);
        if (status == 0) status = wait_status;
    }
    if (event->notify_fd.raw >= 16) {
        const int64_t notify_status = lpr_close_native_fd_if_open(
            (uint64_t)event->notify_fd.raw);
        if (status == 0) status = notify_status;
    }
    if (was_signalfd) {
        lpr_signalfd_refresh_mask();
        const int64_t mask_status = lpr_linux_sync_native_signal_mask();
        if (status == 0) status = mask_status;
    }
    if (was_inotify && inotify_mapping >= 4096u &&
        inotify_mapping_bytes != 0)
    {
        const int64_t map_status = lpr_pacha_status_to_errno(
            lpr_pacha_syscall2(
                PACHAOS_SYSCALL_MUNMAP,
                inotify_mapping,
                inotify_mapping_bytes));
        if (status == 0) status = map_status;
    }
    return status;
}

static int64_t lpr_ops_dmabuf_close(void *state)
{
    const lpr_dmabuf_backend_t *dmabuf = state;
    int64_t close_status = 0;
    if (dmabuf->native.raw >= 0) {
        close_status = lpr_pacha_status_to_errno(lpr_pacha_syscall1(
            PACHAOS_SYSCALL_FD_CLOSE,
            (uint64_t)dmabuf->native.raw));
    }
    const int transfer_lease =
        (dmabuf->reserved0 & LPR_BACKEND_TRANSFER_LEASE) != 0;
    const int64_t release_status = !transfer_lease && dmabuf->token != 0 ?
        lpr_drm_prime_ref(GPUD_DRM_OP_PRIME_RELEASE, dmabuf->token) : 0;
    const int64_t lease_status = dmabuf->lease_fd.raw >= 16 ?
        lpr_close_native_fd_if_open((uint64_t)dmabuf->lease_fd.raw) : 0;
    return close_status != 0 ? close_status :
        (release_status != 0 ? release_status : lease_status);
}

static int64_t lpr_ops_sync_file_close(void *state)
{
    const lpr_sync_file_backend_t *sync_file = state;
    return sync_file->wait_fd.raw >= 16 ?
        lpr_close_native_fd_if_open(
            (uint64_t)sync_file->wait_fd.raw) : 0;
}

static int64_t lpr_ops_epoll_close(void *state)
{
    const lpr_epoll_backend_t *epoll = state;
    int64_t status = 0;
    if (epoll->wait_fd.raw >= 16)
        status = lpr_close_native_fd_if_open(
            (uint64_t)epoll->wait_fd.raw);
    if (epoll->notify_fd.raw >= 16) {
        const int64_t notify_status = lpr_close_native_fd_if_open(
            (uint64_t)epoll->notify_fd.raw);
        if (status == 0) status = notify_status;
    }
    if (epoll->instance >= 4096 && epoll->map_bytes != 0) {
        const int64_t map_status = lpr_pacha_status_to_errno(lpr_pacha_syscall2(
            PACHAOS_SYSCALL_MUNMAP,
            epoll->instance,
            epoll->map_bytes));
        if (status == 0) status = map_status;
    }
    return status;
}

static int64_t lpr_fd_close_backend(uint8_t ops_id, void *state)
{
    switch (ops_id) {
    case LPR_FD_OPS_CGROUP: return lpr_cgroup_close(state);
    case LPR_FD_OPS_FILED: return lpr_ops_filed_close(state);
    case LPR_FD_OPS_DEVICE: return lpr_device_description_close(state);
    case LPR_FD_OPS_INSTALL_DISK:
        return lpr_block_close_state(state);
    case LPR_FD_OPS_TTY: return lpr_ops_tty_close(state);
    case LPR_FD_OPS_DRM: return lpr_ops_drm_close(state);
    case LPR_FD_OPS_INPUT: return lpr_ops_input_close(state);
    case LPR_FD_OPS_AUDIO: return lpr_close_native_fd_if_open((uint64_t)((lpr_audio_backend_t *)state)->native.raw);
    case LPR_FD_OPS_PIPE: return lpr_ops_pipe_close(state);
    case LPR_FD_OPS_EVENT: return lpr_ops_event_close(state);
    case LPR_FD_OPS_SOCKET: return lpr_socket_close_backend(state);
    case LPR_FD_OPS_UNIX: return lpr_unix_socket_close(state);
    case LPR_FD_OPS_EPOLL: return lpr_ops_epoll_close(state);
    case LPR_FD_OPS_DMABUF: return lpr_ops_dmabuf_close(state);
    case LPR_FD_OPS_SYNC_FILE: return lpr_ops_sync_file_close(state);
    default: return 0;
    }
}

static uint64_t lpr_transfer_input_handle(uint64_t token)
{
    return token & 0x00ffffffffffffffull;
}

static pacha_fd_t lpr_transfer_duplicate_capability(pacha_fd_t source_fd)
{
    struct pacha_fd_info info;
    lpr_memset(&info, 0, sizeof(info));
    if (source_fd < 16 ||
        !lpr_native_fd_info((uint64_t)(uint32_t)source_fd, &info) ||
        (info.rights & (PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER)) !=
            (PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER))
        return -LPR_LINUX_EBADF;
    const int64_t duplicate = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_FCNTL,
        (uint64_t)(uint32_t)source_fd,
        PACHA_FD_FCNTL_DUP,
        16,
        info.rights);
    return duplicate >= 16 && duplicate < PACHA_THREAD_SELF_FD ? duplicate : (int)lpr_pacha_status_to_errno(duplicate);
}

int lpr_fd_transfer_prepare(
    const lpr_fd_pin_t *pin,
    struct unix_transfer_item *item,
    pacha_fd_t *capability_fds,
    uint32_t capability_capacity,
    uint32_t *out_capability_count)
{
    if (pin == 0 || pin->state == 0 || item == 0 || out_capability_count == 0)
        return -LPR_LINUX_EINVAL;
    lpr_memset(item, 0, sizeof(*item));
    *out_capability_count = 0;
    item->provider = pin->ops_id;
    item->rights = pin->effective_rights;
    if (pin->ops_id == LPR_FD_OPS_DEVICE) {
        lpr_device_backend_t *device = pin->state;
        if (!device->active || !lpr_device_kind_supported(device->major, device->minor))
            return -LPR_LINUX_EOPNOTSUPP;
        if (!capability_fds || capability_capacity < 1) return -LPR_LINUX_EMSGSIZE;
        const int status = lpr_device_description_ensure(device);
        if (status) return status;
        const pacha_fd_t description = lpr_transfer_duplicate_capability(device->description_fd.raw);
        if (description < 0) return description;
        item->object = ((uint64_t)device->major << 8) | device->minor;
        item->flags = device->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 1;
        capability_fds[0] = description;
        *out_capability_count = 1;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_UNIX) {
        struct lpr_unix_socket *socket = pin->state;
        int status = lpr_unix_socket_adopt(socket);
        if (status) return status;
        const uint32_t rights = LPR_FD_RIGHT_READ | LPR_FD_RIGHT_WRITE | LPR_FD_RIGHT_DUP |
            LPR_FD_RIGHT_STAT | LPR_FD_RIGHT_IOCTL;
        if (socket->process_token != lpr_supervisor_token || !socket->socket) return -LPR_LINUX_ENOTCONN;
        if (pin->effective_rights != rights) return -LPR_LINUX_EOPNOTSUPP;
        *item = (struct unix_transfer_item){ .provider = UNIX_TRANSFER_SOCKET, .object = socket->socket };
        return 0; /* unixd retains the authenticated OFD, not local VMO numbers. */
    }
    if (pin->ops_id == LPR_FD_OPS_SOCKET) {
        const lpr_socket_backend_t *socket=pin->state;
        if(socket->domain!=16 || !socket->handle || socket->wait_fd.raw<16)
            return -LPR_LINUX_EOPNOTSUPP;
        if(!capability_fds || capability_capacity<2) return -LPR_LINUX_EMSGSIZE;
        pacha_fd_t wait=lpr_transfer_duplicate_capability(socket->wait_fd.raw);
        if(wait<0)return wait;
        pacha_fd_t lease=-1,remote=-1;
        int status=lpr_native_wait_pair(&lease,&remote);
        if(!status)status=(int)lpr_netd_transfer_hold(socket->handle,remote);
        if(remote>=16)(void)lpr_close_native_fd_if_open(remote);
        if(status){
            (void)lpr_close_native_fd_if_open(wait);
            if(lease>=16)(void)lpr_close_native_fd_if_open(lease);
            return status;
        }
        /* As for fork/exec, the service's existing transfer lease retains
         * one OFD reference until every escrow/imported lease copy closes.
         * Virtual mappings/locks are reconstructed, never sent as metadata. */
        item->object=socket->handle;
        item->provider_data=socket->domain | ((uint32_t)socket->type<<8) |
            ((uint32_t)socket->protocol<<16);
        item->flags=socket->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count=2;
        capability_fds[0]=wait;capability_fds[1]=lease;*out_capability_count=2;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_FILED) {
        unix_profile_fd_inventory(0);
        UP_BEGIN(export_total, UP_FD_TRANSFER, LPR_FD_OPS_FILED, UP_TOTAL);
        const lpr_filed_backend_t *filed = pin->state;
        const int64_t binding_status = lpr_filed_endpoint_ready();
        if (binding_status) return binding_status;
        /* SCM_RIGHTS transfers an open file description, not a pathname or a
         * memfd-only object.  filed's transfer lease already preserves that
         * description for every regular filed handle, including POSIX shm. */
        if (filed->handle == 0 || filed->handle > UINT32_MAX)
            return -LPR_LINUX_EOPNOTSUPP;
        if (capability_fds == 0 || capability_capacity < 1)
            return -LPR_LINUX_EMSGSIZE;
        pacha_fd_t lease_fd = -1;
        pacha_fd_t remote_lease_fd = -1;
        UP_BEGIN(pair_time, UP_FD_TRANSFER, LPR_FD_OPS_FILED, UP_SETUP);
        const int pair_status = lpr_filed_lease_pair(&lease_fd, &remote_lease_fd);
        UP_END(pair_time);
        if (pair_status != 0) return pair_status;
        uint64_t ticket = 0;
        UP_BEGIN(dup_time, UP_FD_TRANSFER, LPR_FD_OPS_FILED, UP_CALL);
        const int64_t status = lpr_filed_transfer_dup_handle(
            filed->handle, 0, remote_lease_fd, &ticket);
        UP_END(dup_time);
        if (status != 0) {
            (void)lpr_close_native_fd_if_open((uint64_t)lease_fd);
            (void)lpr_close_native_fd_if_open((uint64_t)remote_lease_fd);
            return (int)status;
        }
        if (ticket == 0 || ticket > UINT32_MAX) {
            (void)lpr_close_native_fd_if_open((uint64_t)lease_fd);
            return -LPR_LINUX_EIO;
        }
        item->object = ticket |
            ((uint64_t)filed->reserved1 << 32u);
        item->provider_data = filed->mode;
        item->flags = filed->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 1;
        capability_fds[0] = lease_fd;
        *out_capability_count = 1;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_TTY) {
        const lpr_tty_backend_t *tty = pin->state;
        /* Preserve the open endpoint's role, including across repeated
         * transfers (GApplication forwards the invoking terminal's stdin).
         * termd's lease retains that same open description. */
        if (!tty->active || tty->handle == 0 || tty->wait_fd.raw < 16 ||
            tty->reserved0 > LPR_TTY_BACKEND_PTY_SLAVE)
            return -LPR_LINUX_EOPNOTSUPP;
        if (capability_fds == 0 || capability_capacity < (tty->metadata.active ? 3u : 2u))
            return -LPR_LINUX_EMSGSIZE;
        const pacha_fd_t wait_fd =
            lpr_transfer_duplicate_capability(tty->wait_fd.raw);
        if (wait_fd < 0) return wait_fd;
        pacha_fd_t lease_fd = -1;
        pacha_fd_t remote_lease_fd = -1;
        const int pair_status =
            lpr_native_wait_pair(&lease_fd, &remote_lease_fd);
        if (pair_status != 0) {
            (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
            return pair_status;
        }
        uint64_t handle = 0;
        const int64_t status = lpr_termd_transfer_dup_handle(
            tty->handle, remote_lease_fd, &handle);
        if (status != 0 || handle != tty->handle) {
            (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
            (void)lpr_close_native_fd_if_open((uint64_t)lease_fd);
            (void)lpr_close_native_fd_if_open(
                (uint64_t)remote_lease_fd);
            return status != 0 ? (int)status : -LPR_LINUX_EIO;
        }
        item->object = handle;
        item->provider_data = tty->reserved0;
        item->flags = tty->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 2;
        capability_fds[0] = wait_fd;
        capability_fds[1] = lease_fd;
        *out_capability_count = 2;
        if (tty->metadata.active) {
            lpr_fd_pin_t inode_pin=*pin;
            inode_pin.ops_id=LPR_FD_OPS_FILED;
            inode_pin.state=(void*)&tty->metadata;
            inode_pin.effective_rights=LPR_FD_RIGHT_STAT|LPR_FD_RIGHT_DUP;
            struct unix_transfer_item inode_item;
            uint32_t count=0;
            int error=lpr_fd_transfer_prepare(&inode_pin,&inode_item,capability_fds+2,
                capability_capacity-2,&count);
            if (error) {
                (void)lpr_close_native_fd_if_open(wait_fd);
                (void)lpr_close_native_fd_if_open(lease_fd);
                *out_capability_count=0;
                return error;
            }
            item->metadata_object=inode_item.object;
            item->capability_count=3;
            *out_capability_count=3;
        }
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_INPUT) {
        const lpr_input_backend_t *input = pin->state;
        if (input->handle == 0 || input->handle > 0x00ffffffffffffffull ||
            input->wait_fd.raw < 16)
            return -LPR_LINUX_EOPNOTSUPP;
        if (capability_fds == 0 || capability_capacity < 3)
            return -LPR_LINUX_EMSGSIZE;
        const pacha_fd_t wait_fd = lpr_transfer_duplicate_capability(input->wait_fd.raw);
        if (wait_fd < 0) return wait_fd;
        const pacha_fd_t ring_fd = lpr_transfer_duplicate_capability(input->ring_fd.raw);
        if (ring_fd < 0) {
            (void)lpr_close_native_fd_if_open(wait_fd);
            return ring_fd;
        }
        pacha_fd_t lease_fd = -1;
        uint64_t ticket = input->handle;
        if (input->reserved1 & LPR_BACKEND_TRANSFER_LEASE) {
            /* A forwarding broker retains the received OFD lease; it need
             * not have authority to open arbitrary input devices. */
            lease_fd = lpr_transfer_duplicate_capability(input->lease_fd.raw);
            if (lease_fd < 0) {
                (void)lpr_close_native_fd_if_open(wait_fd);
                (void)lpr_close_native_fd_if_open(ring_fd);
                return lease_fd;
            }
        } else {
            pacha_fd_t remote_lease_fd = -1;
            const int pair_status = lpr_native_wait_pair(&lease_fd, &remote_lease_fd);
            if (pair_status != 0) {
                (void)lpr_close_native_fd_if_open(wait_fd);
                (void)lpr_close_native_fd_if_open(ring_fd);
                return pair_status;
            }
            const int64_t status = lpr_input_transfer_dup_handle(
                input->handle, remote_lease_fd, &ticket);
            if (status != 0) {
                (void)lpr_close_native_fd_if_open(ring_fd);
                (void)lpr_close_native_fd_if_open(wait_fd);
                (void)lpr_close_native_fd_if_open(lease_fd);
                (void)lpr_close_native_fd_if_open(remote_lease_fd);
                return (int)status;
            }
            if (ticket != input->handle) {
                (void)lpr_close_native_fd_if_open(ring_fd);
                (void)lpr_close_native_fd_if_open(wait_fd);
                (void)lpr_close_native_fd_if_open(lease_fd);
                return -LPR_LINUX_EIO;
            }
        }
        item->object = ticket | ((uint64_t)input->event_index << 56u);
        item->flags = input->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 3;
        capability_fds[0] = wait_fd;
        capability_fds[1] = lease_fd;
        capability_fds[2] = ring_fd;
        *out_capability_count = 3;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_DRM) {
        const lpr_drm_backend_t *drm = pin->state;
        if (drm->handle == 0 || drm->wait_fd.raw < 16)
            return -LPR_LINUX_EOPNOTSUPP;
        if (capability_fds == 0 || capability_capacity < 2)
            return -LPR_LINUX_EMSGSIZE;
        const pacha_fd_t wait_fd = lpr_transfer_duplicate_capability(drm->wait_fd.raw);
        if (wait_fd < 0) return wait_fd;
        pacha_fd_t lease_fd = -1;
        uint64_t ticket = drm->handle;
        if (drm->reserved1 & LPR_BACKEND_TRANSFER_LEASE) {
            /* The imported lease already retains this OFD until every
             * escrow/recipient copy closes. Forward that authority without
             * requiring the broker to have a global GPU client endpoint. */
            lease_fd = lpr_transfer_duplicate_capability(drm->lease_fd.raw);
            if (lease_fd < 0) {
                (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
                return lease_fd;
            }
        } else {
            pacha_fd_t remote_lease_fd = -1;
            const int pair_status = lpr_native_wait_pair(&lease_fd, &remote_lease_fd);
            if (pair_status != 0) {
                (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
                return pair_status;
            }
            const int64_t status = lpr_drm_transfer_dup_handle(
                drm->handle, remote_lease_fd, &ticket);
            if (status != 0) {
                (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
                (void)lpr_close_native_fd_if_open((uint64_t)lease_fd);
                (void)lpr_close_native_fd_if_open((uint64_t)remote_lease_fd);
                return (int)status;
            }
            if (ticket != drm->handle) {
                (void)lpr_close_native_fd_if_open((uint64_t)wait_fd);
                (void)lpr_close_native_fd_if_open((uint64_t)lease_fd);
                return -LPR_LINUX_EIO;
            }
        }
        /* Descriptive metadata only: gpud keeps the node authority on the
         * unchanged handle/session, independently of this sender value. */
        item->provider_data = drm->node_kind;
        item->object = ticket;
        item->flags = drm->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 2;
        capability_fds[0] = wait_fd;
        capability_fds[1] = lease_fd;
        *out_capability_count = 2;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_DMABUF) {
        const lpr_dmabuf_backend_t *dmabuf = pin->state;
        if (dmabuf->token == 0 || dmabuf->native.raw < 16)
            return -LPR_LINUX_EOPNOTSUPP;
        if (capability_fds == 0 || capability_capacity < 2)
            return -LPR_LINUX_EMSGSIZE;
        const pacha_fd_t native_fd =
            lpr_transfer_duplicate_capability(dmabuf->native.raw);
        if (native_fd < 0) return native_fd;
        /* Preserve the object's authenticated CPU-sync endpoint. A fresh
         * close-only channel registered by token would not prove ownership.
         * Native dup retains the peer until every transferred holder closes. */
        const pacha_fd_t lease_fd =
            lpr_transfer_duplicate_capability(dmabuf->lease_fd.raw);
        if (lease_fd < 0) {
            (void)lpr_close_native_fd_if_open((uint64_t)native_fd);
            return lease_fd;
        }
        item->object = dmabuf->token;
        item->flags = dmabuf->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 2;
        capability_fds[0] = native_fd;
        capability_fds[1] = lease_fd;
        *out_capability_count = 2;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_PIPE) {
        const lpr_pipe_backend_t *pipe = pin->state;
        if (!pipe->active || pipe->native.raw < 16) return -LPR_LINUX_EBADF;
        if (!capability_fds || capability_capacity < 1) return -LPR_LINUX_EMSGSIZE;
        const pacha_fd_t native = lpr_transfer_duplicate_capability(pipe->native.raw);
        if (native < 0) return native;
        /* Retain the existing endpoint, including its peer and shared flags.
         * Closing the sender must not turn a transferred pipe into EOF. */
        item->object = 1;
        item->flags = pipe->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 1;
        capability_fds[0] = native;
        *out_capability_count = 1;
        return 0;
    }
    if (pin->ops_id == LPR_FD_OPS_SYNC_FILE) {
        const lpr_sync_file_backend_t *sync_file = pin->state;
        if (sync_file->wait_fd.raw < 16 || capability_fds == 0 ||
            capability_capacity < 1)
            return -LPR_LINUX_EOPNOTSUPP;
        const pacha_fd_t wait_fd =
            lpr_transfer_duplicate_capability(sync_file->wait_fd.raw);
        if (wait_fd < 0) return wait_fd;
        item->object = 1;
        item->flags =
            sync_file->flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC;
        item->capability_count = 1;
        capability_fds[0] = wait_fd;
        *out_capability_count = 1;
        return 0;
    }
    return -LPR_LINUX_EOPNOTSUPP;
}


int lpr_fd_transfer_stage_batch(
    const struct unix_transfer_item *items,
    uint32_t item_count,
    const pacha_fd_t *capability_fds,
    uint32_t capability_count,
    uint32_t receive_flags,
    int *out_fds)
{
    const uint64_t known_rights = LPR_FD_RIGHT_READ | LPR_FD_RIGHT_WRITE |
        LPR_FD_RIGHT_IOCTL | LPR_FD_RIGHT_STAT | LPR_FD_RIGHT_MMAP |
        LPR_FD_RIGHT_DUP;
    if (items == 0 || out_fds == 0 || item_count == 0 ||
        item_count > UNIX_TRANSFER_BATCH ||
        capability_count > PACHA_IPC_MAX_TRANSFER_FDS ||
        capability_fds == 0 ||
        (receive_flags & ~(uint32_t)LPR_LINUX_O_CLOEXEC) != 0)
        return -LPR_LINUX_EINVAL;
    lpr_fd_install_t installs[UNIX_TRANSFER_BATCH];
    void *states[UNIX_TRANSFER_BATCH];
    lpr_linux_fd_t installed[UNIX_TRANSFER_BATCH];
    lpr_memset(installs, 0, sizeof(installs));
    lpr_memset(states, 0, sizeof(states));
    lpr_memset(installed, 0, sizeof(installed));
    uint32_t prepared_count = 0;
    uint32_t next_capability = 0;
    int status = 0;
    for (; prepared_count < item_count; ++prepared_count) {
        const struct unix_transfer_item *item = &items[prepared_count];
        if (item->object == 0 || (item->metadata_object && item->provider!=LPR_FD_OPS_TTY) ||
            (item->provider != LPR_FD_OPS_TTY &&
             item->provider != LPR_FD_OPS_FILED && item->provider != LPR_FD_OPS_SOCKET &&
             item->provider != LPR_FD_OPS_DRM &&
             item->provider_data != 0) ||
            (item->rights & ~known_rights) != 0 ||
            item->capability_first != next_capability ||
            item->capability_count > capability_count - next_capability)
        {
            status = -LPR_LINUX_EINVAL;
            break;
        }
        const pacha_fd_t *item_capabilities = capability_fds + next_capability;
        uint64_t handle = item->object;
        if (item->provider == LPR_FD_OPS_DEVICE) {
            const uint32_t access = item->flags & LPR_LINUX_O_ACCMODE;
            const uint64_t allowed = LPR_FD_RIGHT_STAT | LPR_FD_RIGHT_DUP | LPR_FD_RIGHT_IOCTL |
                (access != LPR_LINUX_O_WRONLY ? LPR_FD_RIGHT_READ : 0) |
                (access != LPR_LINUX_O_RDONLY ? LPR_FD_RIGHT_WRITE : 0);
            if (item->object > 0xffff || access > LPR_LINUX_O_RDWR ||
                !lpr_device_kind_supported((unsigned)(item->object >> 8), (unsigned)(item->object & 255)) ||
                (item->rights & ~allowed) || item->capability_count != 1 ||
                !lpr_device_description_capability_valid(item_capabilities[0])) {
                status = -LPR_LINUX_EINVAL;
                break;
            }
        } else if (item->provider == LPR_FD_OPS_FILED) {
            if (item->capability_count != 1 || item_capabilities[0] < 16 ||
                (item->object >> 40u) != 0 || item->provider_data > UINT16_MAX)
            {
                status = -LPR_LINUX_EINVAL;
                break;
            }
            handle = (uint32_t)item->object;
        } else if (item->provider == LPR_FD_OPS_SOCKET) {
            uint32_t domain=item->provider_data & 255u;
            uint32_t type=(item->provider_data>>8)&255u,protocol=item->provider_data>>16;
            struct pacha_fd_info wait,lease;
            if(domain!=16 || (type!=2 && type!=3) || (protocol!=0 && protocol!=15) ||
                !(item->object & (UINT64_C(1)<<62)) || (item->object>>63) ||
                item->capability_count!=2 || item_capabilities[0]<16 || item_capabilities[1]<16 ||
                !lpr_native_fd_info(item_capabilities[0],&wait) ||
                !lpr_native_fd_info(item_capabilities[1],&lease) ||
                wait.kind!=PACHA_FD_KIND_CHANNEL || lease.kind!=PACHA_FD_KIND_CHANNEL ||
                !(wait.rights&PACHA_FD_RIGHT_POLL) || !(lease.rights&PACHA_FD_RIGHT_CLOSE)) {
                status=-LPR_LINUX_EINVAL;break;
            }
        } else if (item->provider == LPR_FD_OPS_TTY) {
            if (item->capability_count != (item->metadata_object ? 3u : 2u) ||
                item->metadata_object>UINT32_MAX ||
                (item->metadata_object && item_capabilities[2]<16) ||
                item->provider_data > LPR_TTY_BACKEND_PTY_SLAVE ||
                item_capabilities[0] < 16 || item_capabilities[1] < 16)
            {
                status = -LPR_LINUX_EINVAL;
                break;
            }
        } else if (item->provider == LPR_FD_OPS_INPUT) {
            if (item->capability_count != 3 || item_capabilities[0] < 16 ||
                item_capabilities[1] < 16 || item_capabilities[2] < 16)
            {
                status = -LPR_LINUX_EINVAL;
                break;
            }
            handle = lpr_transfer_input_handle(item->object);
        } else if (item->provider == LPR_FD_OPS_DRM) {
            if (item->provider_data > LPR_DRM_NODE_RENDER ||
                item->capability_count != 2 || item_capabilities[0] < 16 ||
                item_capabilities[1] < 16)
            {
                status = -LPR_LINUX_EINVAL;
                break;
            }
        } else if (item->provider == LPR_FD_OPS_DMABUF) {
            struct pacha_fd_info view;
            struct pacha_fd_info lease;
            const uint64_t view_rights = PACHA_FD_RIGHT_DUP |
                PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_CLOSE |
                PACHA_FD_RIGHT_MAP_READ |
                (((item->flags & LPR_LINUX_O_ACCMODE) == LPR_LINUX_O_RDWR) ?
                    PACHA_FD_RIGHT_MAP_WRITE : 0);
            const uint64_t lease_rights = GPUD_DRM_PRIME_OWNER_RIGHTS;
            lpr_memset(&view, 0, sizeof(view));
            lpr_memset(&lease, 0, sizeof(lease));
            if (item->capability_count != 2 || item_capabilities[0] < 16 ||
                item_capabilities[1] < 16 ||
                !lpr_native_fd_info(
                    (uint64_t)(uint32_t)item_capabilities[0], &view) ||
                !lpr_native_fd_info(
                    (uint64_t)(uint32_t)item_capabilities[1], &lease) ||
                view.kind != PACHA_FD_KIND_VMO || !view.size ||
                view.rights != view_rights ||
                lease.kind != PACHA_FD_KIND_CHANNEL || lease.size ||
                (lease.rights & lease_rights) != lease_rights ||
                ((item->flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDWR &&
                 (item->flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY))
            {
                status = -LPR_LINUX_EINVAL;
                break;
            }
        } else if (item->provider == LPR_FD_OPS_PIPE) {
            struct pacha_fd_info info;
            if (item->object != 1 || item->capability_count != 1 ||
                item_capabilities[0] < 16 ||
                !lpr_native_fd_info(item_capabilities[0], &info) ||
                info.kind != PACHA_FD_KIND_PIPE) {
                status = -LPR_LINUX_EINVAL;
                break;
            }
            const uint32_t flags = lpr_pipe_flags_from_info(&info);
            const uint64_t allowed = LPR_FD_RIGHT_STAT | LPR_FD_RIGHT_DUP |
                LPR_FD_RIGHT_IOCTL |
                ((info.rights & PACHA_FD_RIGHT_READ) ? LPR_FD_RIGHT_READ : 0) |
                ((info.rights & PACHA_FD_RIGHT_WRITE) ? LPR_FD_RIGHT_WRITE : 0);
            if ((item->rights & ~allowed) ||
                (item->flags & LPR_LINUX_O_ACCMODE) != (flags & LPR_LINUX_O_ACCMODE) ||
                (item->flags & ~(uint32_t)(LPR_LINUX_O_ACCMODE | LPR_LINUX_O_NONBLOCK))) {
                status = -LPR_LINUX_EINVAL;
                break;
            }
        } else if (item->provider == LPR_FD_OPS_SYNC_FILE) {
            if (item->object != 1 || item->capability_count != 1 ||
                item_capabilities[0] < 16)
            {
                status = -LPR_LINUX_EINVAL;
                break;
            }
        } else {
            status = -LPR_LINUX_EOPNOTSUPP;
            break;
        }
        const uint64_t state_bytes =
            lpr_backend_state_bytes_for_ops((uint8_t)item->provider);
        states[prepared_count] = lpr_backend_state_alloc(state_bytes);
        if (states[prepared_count] == 0) {
            status = -LPR_LINUX_ENOMEM;
            break;
        }
        const uint64_t linux_flags = item->flags | receive_flags;
        if (item->provider == LPR_FD_OPS_DEVICE) {
            lpr_device_backend_t *device = states[prepared_count];
            device->active = 1;
            device->major = (uint8_t)(item->object >> 8);
            device->minor = (uint8_t)item->object;
            device->flags = (uint32_t)linux_flags;
            device->description_fd.raw = item_capabilities[0];
            status = lpr_device_description_map(device);
            if (status) {
                (void)lpr_backend_state_free(states[prepared_count], state_bytes);
                states[prepared_count] = 0;
                break;
            }
        } else if (item->provider == LPR_FD_OPS_FILED) {
            lpr_filed_backend_t *filed = states[prepared_count];
            const uint64_t escrow_handle = handle;
            status = lpr_filed_adopt(&handle, item_capabilities[0]);
            if (status) {
                (void)lpr_backend_state_free(states[prepared_count], state_bytes);
                states[prepared_count] = 0;
                break;
            }
            filed->active = 1;
            filed->flags = (uint32_t)linux_flags;
            filed->handle = handle;
            filed->mode = (uint16_t)item->provider_data;
            filed->lease_handle = escrow_handle;
            filed->reserved1 = (uint8_t)(item->object >> 32u);
            filed->reserved2 |= LPR_BACKEND_TRANSFER_LEASE;
            filed->lease_fd.raw = item_capabilities[0];
        } else if (item->provider == LPR_FD_OPS_SOCKET) {
            lpr_socket_backend_t *socket=states[prepared_count];
            socket->active=1;socket->flags=(uint32_t)linux_flags;socket->handle=handle;
            socket->domain=(uint8_t)item->provider_data;
            socket->type=(uint8_t)(item->provider_data>>8);
            socket->protocol=(uint16_t)(item->provider_data>>16);
            socket->wait_fd.raw=item_capabilities[0];socket->lease_fd.raw=item_capabilities[1];
            socket->reserved1|=LPR_BACKEND_TRANSFER_LEASE;
            status=(int)lpr_netd_readiness_import(socket);
            if(status){
                (void)lpr_backend_state_free(states[prepared_count],state_bytes);
                states[prepared_count]=NULL;break;
            }
        } else if (item->provider == LPR_FD_OPS_TTY) {
            lpr_tty_backend_t *tty = states[prepared_count];
            tty->active = 1;
            tty->flags = (uint32_t)linux_flags;
            tty->handle = handle;
            tty->reserved0 = (uint8_t)item->provider_data;
            tty->wait_fd.raw = item_capabilities[0];
            tty->lease_fd.raw = item_capabilities[1];
            tty->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            if (item->metadata_object) {
                uint64_t inode=item->metadata_object;
                status=lpr_filed_adopt(&inode,item_capabilities[2]);
                if (status) {
                    (void)lpr_backend_state_free(states[prepared_count],state_bytes);
                    states[prepared_count]=0;
                    break;
                }
                tty->metadata=(lpr_filed_backend_t){.active=1,.flags=LPR_LINUX_O_PATH,
                    .handle=inode,.lease_handle=item->metadata_object,
                    .lease_fd.raw=item_capabilities[2],.reserved2=LPR_BACKEND_TRANSFER_LEASE};
            }
        } else if (item->provider == LPR_FD_OPS_INPUT) {
            lpr_input_backend_t *input = states[prepared_count];
            input->active = 1;
            input->flags = (uint32_t)linux_flags;
            input->handle = handle;
            input->event_index = (uint8_t)(item->object >> 56u);
            input->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            input->wait_fd.raw = item_capabilities[0];
            input->lease_fd.raw = item_capabilities[1];
            input->ring_fd.raw = item_capabilities[2];
            input->ring_address = 0;
        } else if (item->provider == LPR_FD_OPS_PIPE) {
            lpr_pipe_backend_t *pipe = states[prepared_count];
            pipe->active = 1;
            pipe->flags = (uint32_t)linux_flags;
            pipe->readable = (linux_flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_WRONLY;
            pipe->writable = (linux_flags & LPR_LINUX_O_ACCMODE) != LPR_LINUX_O_RDONLY;
            pipe->native.raw = item_capabilities[0];
        } else if (item->provider == LPR_FD_OPS_SYNC_FILE) {
            lpr_sync_file_backend_t *sync_file = states[prepared_count];
            sync_file->active = 1;
            sync_file->flags = (uint32_t)linux_flags;
            sync_file->wait_fd.raw = item_capabilities[0];
        } else if (item->provider == LPR_FD_OPS_DMABUF) {
            struct pacha_fd_info view;
            lpr_memset(&view, 0, sizeof(view));
            if (!lpr_native_fd_info(
                    (uint64_t)(uint32_t)item_capabilities[0], &view)) {
                status = -LPR_LINUX_EBADF;
                (void)lpr_backend_state_free(
                    states[prepared_count], state_bytes);
                states[prepared_count] = 0;
                break;
            }
            lpr_dmabuf_backend_t *dmabuf = states[prepared_count];
            dmabuf->active = 1;
            dmabuf->writable = (view.rights & PACHA_FD_RIGHT_MAP_WRITE) != 0;
            dmabuf->reserved0 |= LPR_BACKEND_TRANSFER_LEASE;
            dmabuf->flags = (uint32_t)linux_flags;
            dmabuf->token = handle;
            dmabuf->size = view.size;
            dmabuf->native.raw = item_capabilities[0];
            dmabuf->lease_fd.raw = item_capabilities[1];
        } else {
            lpr_drm_backend_t *drm = states[prepared_count];
            drm->active = 1;
            drm->flags = (uint32_t)linux_flags;
            drm->handle = handle;
            drm->node_kind = (uint8_t)item->provider_data;
            drm->reserved1 |= LPR_BACKEND_TRANSFER_LEASE;
            drm->wait_fd.raw = item_capabilities[0];
            drm->lease_fd.raw = item_capabilities[1];
        }
        lpr_fd_install_t *install = &installs[prepared_count];
        install->ops_id = (uint8_t)item->provider;
        install->fd_flags = lpr_control_fd_flags_from_linux(linux_flags);
        install->access_mode =
            (uint16_t)(linux_flags & LPR_LINUX_O_ACCMODE);
        install->status_flags =
            lpr_control_status_flags_from_linux(linux_flags);
        install->rights = (uint32_t)item->rights;
        install->offset = 0;
        install->backend_state = states[prepared_count];
        install->backend_state_bytes = state_bytes;
        next_capability += item->capability_count;
    }
    if (status == 0 && next_capability != capability_count)
        status = -LPR_LINUX_EINVAL;
    if (status == 0) {
        while (lpr_fd_table_stage_batch(&lpr_control_fd_table, installs, item_count, installed) != 0) {
            const uint64_t capacity = lpr_fd_table_capacity;
            if (capacity >= lpr_fd_table_soft_limit(&lpr_control_fd_table) ||
                lpr_fd_table_ensure_capacity(capacity + item_count) != 0) {
                status = lpr_fd_emfile_result("fd-scm-stage-batch", lpr_fd_table_capacity);
                break;
            }
        }
    }
    if (status != 0) {
        for (uint32_t i = 0; i < prepared_count; ++i) {
            if (states[i] != 0) {
                /* Until staging succeeds the caller still owns received
                 * capabilities. Release only our speculative mapping. */
                if (installs[i].ops_id == LPR_FD_OPS_DEVICE) {
                    const lpr_device_backend_t *device = states[i];
                    if (device->description_map)
                        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP,
                            device->description_map, LPR_DEVICE_DESCRIPTION_BYTES);
                }
                (void)lpr_backend_state_free(
                    states[i], installs[i].backend_state_bytes);
            }
        }
        return status;
    }
    for (uint32_t i = 0; i < item_count; ++i)
        out_fds[i] = (int)installed[i];
    return status;
}

void lpr_fd_unpin(const lpr_fd_pin_t *pin)
{
    lpr_fd_drop_t drop;
    if (lpr_fd_table_unpin(&lpr_control_fd_table, pin, &drop) == 0 && drop.ready) {
        (void)lpr_backend_finish_drop(&drop);
    }
}

int64_t lpr_fd_prepare_dup(uint64_t fd)
{
    if (fd > LPR_LINUX_FD_MAX) {
        return -LPR_LINUX_EBADF;
    }
    lpr_fd_pin_t pin;
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin) != 0) {
        return -LPR_LINUX_EBADF;
    }
    int64_t result = 0;
    if ((pin.effective_rights & LPR_FD_RIGHT_DUP) == 0 || pin.state == 0)
        result = -LPR_LINUX_EBADF;
    else if (pin.ops_id <= LPR_FD_OPS_NONE || pin.ops_id >= LPR_FD_OPS_COUNT)
        result = -LPR_LINUX_EOPNOTSUPP;
    lpr_fd_unpin(&pin);
    return result;
}

static int lpr_fd_io_supported(uint8_t ops_id, uint32_t operation)
{
    switch (ops_id) {
    case LPR_FD_OPS_CGROUP:
    case LPR_FD_OPS_FILED:
    case LPR_FD_OPS_DEVICE:
    case LPR_FD_OPS_INSTALL_DISK:
    case LPR_FD_OPS_TTY:
    case LPR_FD_OPS_PIPE:
    case LPR_FD_OPS_EVENT:
    case LPR_FD_OPS_SOCKET:
        return operation <= 5;
    case LPR_FD_OPS_UNIX:
        return operation <= 5;
    case LPR_FD_OPS_AUDIO:
        return operation == 1 || operation == 3 || operation == 4 || operation == 5;
    case LPR_FD_OPS_DRM:
    case LPR_FD_OPS_INPUT:
        return operation == 0 || operation == 2 || operation == 4 || operation == 5;
    case LPR_FD_OPS_EPOLL:
    case LPR_FD_OPS_DMABUF:
        return operation == 4 || operation == 5;
    case LPR_FD_OPS_SYNC_FILE:
        return operation == 5;
    default:
        return 0;
    }
}

enum { LPR_SIOCGIFNAME = 0x8910, LPR_SIOCGIFINDEX = 0x8933 };

static int64_t lpr_netdev_identity(uint64_t request, uint64_t arg)
{
    if (!arg) return -LPR_LINUX_EFAULT;
    struct { char name[16]; int32_t index; } *ifr = (void *)(uintptr_t)arg;
    if (request == LPR_SIOCGIFINDEX && lpr_memcmp(ifr->name, "net0", sizeof("net0")))
        return -LPR_LINUX_ENODEV;

    /* netd publishes this index only while its primary device is attached. */
    uint64_t handle;
    int64_t status = lpr_filed_open_handle_at((uint64_t)(int64_t)LPR_LINUX_AT_FDCWD,
        "/sys/class/net/net0/ifindex", LPR_LINUX_O_RDONLY, 0, &handle, 0);
    if (status) return status == -LPR_LINUX_ENOENT ? -LPR_LINUX_ENODEV : status;
    char bytes[16];
    kb2_fs_request_t read = {.opcode = KB2_FILESYSTEM_OP_PREAD, .handle = handle,
        .length = sizeof(bytes)};
    kb2_fs_response_t response;
    status = lpr_fs_call(&read, 0, 0, 0, 0, bytes, sizeof(bytes), &response, -1, 0);
    int64_t closed = lpr_filed_close_handle(handle);
    if (status < 0 || closed) return status < 0 ? status : closed;
    size_t n = response.data_length;
    if ((uint64_t)status != n) return -LPR_LINUX_EIO;
    if (n < 2 || n > sizeof(bytes) || bytes[n - 1] != '\n') return -LPR_LINUX_EIO;
    int32_t index = 0;
    for (size_t i = 0; i < n - 1; ++i) {
        int digit = bytes[i] - '0';
        if (digit < 0 || digit > 9 || index > (INT32_MAX - digit) / 10) return -LPR_LINUX_EIO;
        index = index * 10 + digit;
    }
    if (!index) return -LPR_LINUX_ENODEV;
    if (request == LPR_SIOCGIFINDEX) ifr->index = index;
    else {
        if (ifr->index != index) return -LPR_LINUX_ENODEV;
        lpr_memset(ifr->name, 0, sizeof(ifr->name));
        lpr_memcpy(ifr->name, "net0", sizeof("net0"));
    }
    return 0;
}

static int64_t lpr_fd_dispatch_direct(
    const lpr_fd_pin_t *pin,
    uint64_t arg0,
    uint64_t arg1,
    uint32_t operation, unsigned *wait_not_ready __attribute__((unused)))
{
    if (operation == 4 && (arg0 == LPR_SIOCGIFNAME || arg0 == LPR_SIOCGIFINDEX) &&
        (pin->ops_id == LPR_FD_OPS_SOCKET || pin->ops_id == LPR_FD_OPS_UNIX))
        return lpr_netdev_identity(arg0, arg1);
    if (pin->ops_id == LPR_FD_OPS_CGROUP)
        return lpr_cgroup_io(pin, arg0, arg1, operation);
    if (pin->ops_id == LPR_FD_OPS_UNIX) {
        if (operation <= 1) return lpr_unix_socket_io(pin, arg0, arg1, operation == 1, 0, wait_not_ready);
        if (operation <= 3) return arg1 > 1024 ? -LPR_LINUX_EINVAL : arg1 == 0 ? 0 :
            lpr_unix_socket_iov(pin, arg0, arg1, operation == 3, 0, NULL, wait_not_ready);
        if (operation == 4) return lpr_unix_socket_ioctl(pin, arg0, arg1);
        if (operation == 5) return lpr_unix_socket_stat(pin, arg0);
        return -LPR_LINUX_EOPNOTSUPP;
    }
    if (pin->ops_id == LPR_FD_OPS_SOCKET) {
        switch (operation) {
        case 0: return lpr_linux_socket_read(pin->fd, arg0, arg1, wait_not_ready);
        case 1: return lpr_linux_socket_write(pin->fd, arg0, arg1, wait_not_ready);
        case 2: return lpr_linux_socket_readv(pin->fd, arg0, arg1, wait_not_ready);
        case 3: return lpr_linux_socket_writev(pin->fd, arg0, arg1, wait_not_ready);
        case 4: return lpr_linux_socket_ioctl(pin->fd, arg0, arg1);
        case 5: return lpr_linux_socket_fstat(pin->fd, arg0);
        default: return -LPR_LINUX_EOPNOTSUPP;
        }
    }
    /* These public operations already hold an OFD pin. Preserve that
     * identity across adoption, rather than re-looking up a reused FD. */
    if (pin->ops_id == LPR_FD_OPS_FILED &&
        (operation == 1 || operation == 3 || operation == 5)) {
        if (operation == 5) return lpr_filed_fstat_pinned(pin, arg0);
        const int64_t status = lpr_filed_endpoint_ready();
        if (status) return status;
        const lpr_filed_backend_t *file = pin->state;
        return operation == 1 ? lpr_filed_io_handle(KB2_FILESYSTEM_OP_WRITE,
            file->handle, arg0, arg1, 0) : lpr_fs_iov(file->handle, arg0, arg1, 1);
    }
    switch (operation) {
    case 0: return lpr_backend_read(pin, arg0, arg1, wait_not_ready);
    case 1: return lpr_backend_write(pin->fd, arg0, arg1, wait_not_ready);
    case 2: return lpr_backend_readv(pin, arg0, arg1, wait_not_ready);
    case 3: return lpr_backend_writev(pin->fd, arg0, arg1, wait_not_ready);
    case 4: return lpr_backend_ioctl(pin, arg0, arg1, wait_not_ready);
    case 5: return lpr_backend_fstat(pin->fd, arg0);
    default: return -LPR_LINUX_EOPNOTSUPP;
    }
}

static int64_t lpr_fd_dispatch_io(
    uint64_t fd,
    uint64_t arg0,
    uint64_t arg1,
    uint32_t operation, unsigned *wait_not_ready __attribute__((unused)))
{
    if (fd > LPR_LINUX_FD_MAX) {
        return -LPR_LINUX_EBADF;
    }
    lpr_fd_pin_t pin;
    const int boot_observed = lpr_boot_diagnostic_stdio_begin(fd, operation);
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin) != 0) {
        lpr_browser_diag("io-missing", fd, operation, lpr_control_fd_table.entry_count);
        if (boot_observed)
            lpr_boot_diagnostic_emit("stdio.io.missing", fd, operation, 0, -LPR_LINUX_EBADF, 0);
        lpr_boot_diagnostic_stdio_end(boot_observed);
        return -LPR_LINUX_EBADF;
    }
    if (boot_observed)
        lpr_boot_diagnostic_emit("stdio.io.enter", fd, operation,
            ((uint64_t)pin.ops_id << 32) | pin.effective_rights, 0, 0);
    lpr_boot_diagnostic_read_enter(operation, pin.fd, pin.ops_id, arg1);
    uint32_t required_right = 0;
    switch (operation) {
    case 0: required_right = LPR_FD_RIGHT_READ; break;
    case 1: required_right = LPR_FD_RIGHT_WRITE; break;
    case 2: required_right = LPR_FD_RIGHT_READ; break;
    case 3: required_right = LPR_FD_RIGHT_WRITE; break;
    case 4: required_right = LPR_FD_RIGHT_IOCTL; break;
    case 5: required_right = LPR_FD_RIGHT_STAT; break;
    default: break;
    }
    int64_t result = -LPR_LINUX_EOPNOTSUPP;
    if (required_right != 0 && (pin.effective_rights & required_right) == 0)
        result = -LPR_LINUX_EBADF;
    else if (required_right != 0 && lpr_fd_io_supported(pin.ops_id, operation))
        result = lpr_fd_dispatch_direct(&pin, arg0, arg1, operation, wait_not_ready);
    if (pin.ops_id == LPR_FD_OPS_EVENT && result < 0 &&
        result != -LPR_LINUX_EAGAIN && result != -LPR_LINUX_EINTR) {
        lpr_browser_diag("event-io-error", fd, operation, (uint64_t)result);
    }
    lpr_fd_unpin(&pin);
    if (boot_observed)
        lpr_boot_diagnostic_emit("stdio.io.return", fd, operation, 0, result, 0);
    lpr_boot_diagnostic_stdio_end(boot_observed);
    if (operation <= 3)
        lpr_epoll_note_fd_state(
            fd, (operation & 1u) ? LPR_EPOLL_IO_WRITE : LPR_EPOLL_IO_READ,
            result, wait_not_ready);
    return result;
}

int64_t lpr_linux_read(uint64_t fd, uint64_t buffer, uint64_t count, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_fd_dispatch_io(fd, buffer, count, 0, wait_not_ready);
}

int64_t lpr_linux_write(uint64_t fd, uint64_t buffer, uint64_t count, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_fd_dispatch_io(fd, buffer, count, 1, wait_not_ready);
}

int64_t lpr_linux_readv(uint64_t fd, uint64_t iov, uint64_t count, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_fd_dispatch_io(fd, iov, count, 2, wait_not_ready);
}

int64_t lpr_linux_writev(uint64_t fd, uint64_t iov, uint64_t count, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_fd_dispatch_io(fd, iov, count, 3, wait_not_ready);
}

int64_t lpr_linux_ioctl(uint64_t fd, uint64_t request, uint64_t arg, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_fd_dispatch_io(fd, request, arg, 4, wait_not_ready);
}

int64_t lpr_linux_fstat(uint64_t fd, uint64_t statbuf, unsigned *wait_not_ready __attribute__((unused)))
{
    return lpr_fd_dispatch_io(fd, statbuf, 0, 5, wait_not_ready);
}

static int64_t lpr_filed_statfs_handle(uint64_t handle, uint64_t statfsbuf)
{
    if (statfsbuf == 0) return -LPR_LINUX_EFAULT;
    kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_STATFS, .handle = handle};
    kb2_fs_response_t response;
    uint8_t wire[KB2_FILESYSTEM_STATFS_SIZE];
    const int64_t status = lpr_fs_call(&request, 0, 0, 0, 0, wire, sizeof(wire), &response, -1, 0);
    if (!status && response.data_length != sizeof(wire)) return -LPR_LINUX_EIO;
    if (!status) lpr_memcpy((void *)(uintptr_t)statfsbuf, wire, sizeof(wire));
    return status;
}

int64_t lpr_linux_fstatfs(uint64_t fd, uint64_t statfsbuf)
{
    if (statfsbuf == 0) return -LPR_LINUX_EFAULT;
    if (lpr_cgroup_active(fd)) return lpr_cgroup_statfs(statfsbuf);
    if (!lpr_fd_is_filed(fd)) return -LPR_LINUX_EBADF;
    const int64_t binding_status = lpr_filed_endpoint_ready();
    if (binding_status) return binding_status;
    const lpr_filed_backend_t *file = lpr_filed_backend(fd);
    if (file == 0 || file->handle == 0) return -LPR_LINUX_EBADF;
    return lpr_filed_statfs_handle(file->handle, statfsbuf);
}

int64_t lpr_linux_statfs(uint64_t path_raw, uint64_t statfsbuf)
{
    const char *path = (const char *)(uintptr_t)path_raw;
    if (path == 0 || statfsbuf == 0) return -LPR_LINUX_EFAULT;
    int64_t cg_status;
    if (lpr_cgroup_path((uint64_t)-100, path, LPR_CGROUP_STATFS, statfsbuf, &cg_status)) return cg_status;
    uint64_t handle = 0;
    int64_t status = lpr_filed_open_handle_at(
        (uint64_t)(int64_t)LPR_LINUX_AT_FDCWD,
        path,
        LPR_LINUX_O_RDONLY | LPR_LINUX_O_CLOEXEC,
        0,
        &handle,
        0);
    if (status != 0) return status;
    status = lpr_filed_statfs_handle(handle, statfsbuf);
    const int64_t close_status = lpr_filed_close_handle(handle);
    return status != 0 ? status : close_status;
}

int64_t lpr_fd_dispatch_mmap(
    uint64_t addr,
    uint64_t len,
    uint64_t prot,
    uint64_t flags,
    uint64_t fd,
    uint64_t offset, unsigned *wait_not_ready __attribute__((unused)))
{
    if (fd > LPR_LINUX_FD_MAX) {
        return -LPR_LINUX_EBADF;
    }
    lpr_fd_pin_t pin;
    if (lpr_fd_table_pin(&lpr_control_fd_table, (uint32_t)fd, &pin) != 0) {
        return -LPR_LINUX_EBADF;
    }
    int64_t result = -LPR_LINUX_EOPNOTSUPP;
    if ((pin.effective_rights & LPR_FD_RIGHT_MMAP) == 0) {
        result = -LPR_LINUX_EBADF;
    } else if (pin.ops_id == LPR_FD_OPS_FILED ||
        pin.ops_id == LPR_FD_OPS_DRM || pin.ops_id == LPR_FD_OPS_DMABUF)
    {
        result = lpr_backend_mmap(addr, len, prot, flags, pin.fd, offset, wait_not_ready);
    }
    lpr_fd_unpin(&pin);
    return result;
}

int64_t lpr_backend_finish_drop(const lpr_fd_drop_t *drop)
{
    if (drop == 0 || !drop->ready || drop->state == 0 || drop->state_bytes == 0) {
        return 0;
    }
    const int64_t close_status = lpr_fd_close_backend(drop->ops_id, drop->state);
    if (close_status) lpr_browser_diag("backend-close", drop->ops_id,
        (uint64_t)close_status, *(const uint64_t *)((const unsigned char *)drop->state + 8));
    const int64_t free_status =
        lpr_backend_state_free(drop->state, drop->state_bytes);
    return close_status != 0 ? close_status : free_status;
}
