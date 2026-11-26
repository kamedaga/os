#include <inputd/event_ring.h>
#include "inputd_service.h"
#include "input_namespace.h"
#include "linux_subsystem/input/input.h"
#include <filed_client/module_image.h>

#include <pacha/abi.h>
#include <pacha/service_abi.h>
#include <netd/ipc_protocol.h>

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

_Static_assert(INPUTD_INPUT_CAP_KEYBOARD == NETD_INPUT_CAP_KEYBOARD,
    "input keyboard capability ABI");
_Static_assert(INPUTD_INPUT_CAP_RELATIVE == NETD_INPUT_CAP_RELATIVE,
    "input relative capability ABI");
_Static_assert(INPUTD_INPUT_CAP_ABSOLUTE == NETD_INPUT_CAP_ABSOLUTE,
    "input absolute capability ABI");

_Static_assert(INPUTD_INPUT_CAP_TOUCHPAD == NETD_INPUT_CAP_TOUCHPAD,
    "input touchpad capability ABI");

struct inputd_uevent {
    struct inputd_uevent *next;
    uint64_t device;
};

int inputd_service_uevents_pending(const inputd_service_t *service)
{
    return service && service->uevent_head && !service->uevent_error;
}

void inputd_service_uevent_hangup(inputd_service_t *service)
{
    /* Keep unsent events, but do not poll a permanently failed endpoint in
     * a level-triggered loop. Local namespace and input RPCs remain usable. */
    if (service && !service->uevent_error) {
        service->uevent_error = PACHA_ERR_CLOSED;
        fprintf(stderr, "[inputd] netd notification endpoint closed; retaining queued events\n");
    }
}

int inputd_service_flush_uevents(inputd_service_t *service)
{
    if (!service || !service->cfg) return -22;
    if (service->uevent_error) return 0;
    /* Bound work per service turn so hotplug traffic cannot starve evdev. */
    for (unsigned budget = 0; budget < 32 && service->uevent_head; ++budget) {
        struct inputd_uevent *event = service->uevent_head;
        const struct pacha_ipc_msg request = {
            .word0 = PACHA_SERVICE_REQUEST_MAGIC,
            .word1 = NETD_OP_UEVENT_PUBLISH,
            .word2 = event->device,
            /* This existing operation is a notification when word3 is zero. */
            .word3 = 0,
        };
        int status = pacha_ipc_send((pacha_fd_t)service->cfg->netd_endpoint_fd, &request);
        if (status == PACHA_ERR_NOT_READY) return 0;
        if (status) {
            service->uevent_error = status;
            fprintf(stderr, "[inputd] netd notification send failed status=%d; retaining queued events\n",
                status);
            return status;
        }
        service->uevent_head = event->next;
        if (!service->uevent_head) service->uevent_tail = NULL;
        free(event);
    }
    return 0;
}

static int publish_device(
    inputd_service_t *service,
    const struct inputd_public_device *input_device, uint8_t action)
{
    if (service == NULL || service->cfg == NULL || input_device == NULL ||
        input_device->event_index > UINT16_MAX ||
        input_device->capabilities > UINT8_MAX ||
        input_device->pci_segment > UINT16_MAX || input_device->pci_bus > UINT8_MAX ||
        input_device->pci_device > 31 || input_device->pci_function > 7)
        return -22;
    if (service->cfg->netd_endpoint_fd != 0 && service->cfg->netd_endpoint_fd < 16)
        return -22;
    /* Reserve the notification before changing the namespace. Allocation
     * failure is reported to the source, never acknowledged with a lost event.
     * Do not coalesce: ADD/REMOVE order matters when event indices are reused. */
    struct inputd_uevent *event = NULL;
    if (service->cfg->netd_endpoint_fd) {
        event = malloc(sizeof(*event));
        if (!event) return -12;
    }
    /* Publish the namespace before its uevent: Xorg may enumerate immediately
     * on ADD, including on a live system without netd or a fixture rootfs. */
    int status;
    if (action == NETD_UEVENT_REMOVE) {
        status = inputd_namespace_remove(FILED_CLIENT_ENDPOINT_FD, input_device->event_index);
    } else {
        kb_input_device_snapshot_t snapshot;
        status = inputd_input_device_snapshot(input_device->event_index, &snapshot);
        if (!status) status = inputd_namespace_publish(FILED_CLIENT_ENDPOINT_FD,
            input_device, &snapshot);
    }
    if (status) {
        free(event);
        fprintf(stderr, "[inputd] event%u namespace action=%u failed status=%d\n",
            input_device->event_index, action, status);
        return status;
    }
    /* A RAM-only live session has no network service. Input publication to
     * clients still works; only netlink uevents are intentionally absent. */
    if (service->cfg->netd_endpoint_fd == 0) return 0;
    const uint64_t device = netd_input_uevent_encode((netd_input_uevent_descriptor_t){
        .segment = (uint16_t)input_device->pci_segment,
        .bus = (uint8_t)input_device->pci_bus,
        .device = (uint8_t)input_device->pci_device,
        .function = (uint8_t)input_device->pci_function,
        .capabilities = (uint8_t)input_device->capabilities,
        .event_index = (uint16_t)input_device->event_index,
        .action = action,
        .platform = input_device->source_kind == INPUTD_SOURCE_PLATFORM,
    });
    *event = (struct inputd_uevent){.device = device};
    if (service->uevent_tail) service->uevent_tail->next = event;
    else service->uevent_head = event;
    service->uevent_tail = event;
    return 0;
}

int inputd_service_publish_startup_devices(inputd_service_t *service)
{
    if (service == NULL || service->input == NULL) return -22;
    const size_t count = inputd_input_public_device_count(service->input);
    if (count == 0) return 0;
    for (size_t i = 0; i < count; i++) {
        struct inputd_public_device device;
        int status = inputd_input_public_device(service->input, i, &device);
        if (status == 0) status = publish_device(service, &device, NETD_UEVENT_CHANGE);
        if (status != 0) return status;
    }
    return 0;
}

struct source_state {
    uint64_t id, generation, next_sequence;
    uint64_t platform_id;
    uint32_t source_kind;
    int syncing;
};

static struct source_state *find_source(inputd_service_t *service, uint64_t id)
{
    struct source_state *sources = service->sources;
    for (size_t i = 0; i < service->source_count; i++)
        if (sources[i].id == id) return &sources[i];
    return NULL;
}

static int publish_removed(const struct inputd_public_device *device, void *context)
{
    return publish_device(context, device, NETD_UEVENT_REMOVE);
}

static int dispatch_source_page(inputd_service_t *service,
    const struct inputd_source_page *page)
{
    if (!service || !service->input || !page ||
        page->magic != INPUTD_SOURCE_MAGIC || !page->source_id ||
        !page->generation || page->pci_device > 31 || page->pci_function > 7)
        return -22;
    if ((page->source_kind != INPUTD_SOURCE_PCI && page->source_kind != INPUTD_SOURCE_PLATFORM) ||
        (page->source_kind == INPUTD_SOURCE_PCI && page->platform_id) ||
        (page->source_kind == INPUTD_SOURCE_PLATFORM && (!page->platform_id ||
            page->pci_segment || page->pci_bus || page->pci_device || page->pci_function)))
        return -22;
    struct source_state *state = find_source(service, page->source_id);
    if (page->kind == INPUTD_SOURCE_SYNC_BEGIN) {
        /* A repeated begin retries an interrupted sync; a newer generation
         * supersedes an unfinished one after a sandbox restart. */
        if (page->count || (state && page->generation < state->generation))
            return -116;
        if (!state) {
            void *grown = realloc(service->sources,
                (service->source_count + 1) * sizeof(struct source_state));
            if (!grown) return -12;
            service->sources = grown;
            state = &((struct source_state *)grown)[service->source_count++];
            memset(state, 0, sizeof(*state));
            state->id = page->source_id;
        }
        int result = inputd_input_source_begin(service->input,
            page->source_id, page->generation, page->overwritten != 0);
        if (result) return result;
        state->generation = page->generation;
        state->source_kind = page->source_kind;
        state->platform_id = page->platform_id;
        state->next_sequence = page->sequence;
        state->syncing = 1;
        return 0;
    }
    if (!state || page->generation != state->generation ||
        page->source_kind != state->source_kind || page->platform_id != state->platform_id)
        return -116;
    if (page->kind == INPUTD_SOURCE_DEVICE) {
        if (!state->syncing || page->count != 1) return -22;
        const struct kobox_linux_input_device_info *info =
            (const void *)page->payload;
        struct kobox_linux_input_device_info expanded;
        if (!page->device_info_bytes) {
            /* Older producers sent a contiguous value array and cleared the
             * rest of their transfer page. They have no axis calibration. */
            size_t prefix = offsetof(struct kobox_linux_input_device_info, abs);
            memset(&expanded, 0, sizeof(expanded));
            memcpy(&expanded, info, prefix);
            for (unsigned axis = 0; axis < 64; ++axis)
                memcpy(&expanded.abs[axis].value, page->payload + prefix + axis * sizeof(int32_t), sizeof(int32_t));
            info = &expanded;
        } else if (page->device_info_bytes != sizeof(*info)) return -22;
        struct inputd_public_device published;
        int result = inputd_input_source_device(service->input,
            page->source_id, page->generation, page->source_kind, page->platform_id, page->pci_segment,
            page->pci_bus, page->pci_device, page->pci_function, info,
            &published);
        if (result > 0)
            result = publish_device(service, &published, NETD_UEVENT_ADD);
        if (!result)
            result = inputd_input_source_mark_published(service->input,
                page->source_id, page->generation, info->id);
        return result;
    }
    if (page->kind == INPUTD_SOURCE_SYNC_END) {
        if (!state->syncing || page->count) return -22;
        int result = inputd_input_source_end(service->input,
            page->source_id, page->generation, publish_removed, service);
        if (!result) state->syncing = 0;
        return result;
    }
    if (page->kind == INPUTD_SOURCE_EVENTS) {
        if (state->syncing || page->count > INPUTD_SOURCE_RECORD_MAX)
            return -22;
        const struct kobox_linux_input_record *records =
            (const void *)page->payload;
        for (uint32_t i = 0; i < page->count; i++)
            if (records[i].sequence != state->next_sequence + i)
                return -116;
        int result = inputd_input_source_events(service->input,
            page->source_id, page->generation, records, page->count);
        if (!result) state->next_sequence += page->count;
        return result;
    }
    return -95;
}

/* Finish malformed calls too: a new receive cannot overwrite an implicit reply. */
static int reject_call(int status)
{
    const struct pacha_ipc_msg reply = {.word1 = (uint64_t)(int64_t)status};
    (void)pacha_ipc_reply(PACHA_IPC_REPLY_IMPLICIT, &reply);
    return status;
}

int inputd_service_source_dispatch(inputd_service_t *service,
    const struct pacha_ipc_msg *request, const struct pacha_ipc_fd *fds)
{
    if (!service || !request || !fds)
        return reject_call(-22);
    if (request->fd_count != 1) {
        for (uint64_t i = 0; i < request->fd_count; i++)
            if (fds[i].fd >= 16) (void)pacha_fd_close((pacha_fd_t)fds[i].fd);
        return reject_call(-22);
    }
    const pacha_fd_t page_fd = (pacha_fd_t)fds[0].fd;
    const pacha_fd_t reply_fd = PACHA_IPC_REPLY_IMPLICIT;
    if (page_fd < 16) {
        if (page_fd >= 16) (void)pacha_fd_close(page_fd);
        return reject_call(-22);
    }
    const struct inputd_source_page *page = pacha_mmap(page_fd,
        INPUTD_SOURCE_PAGE_BYTES, PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
    int status = -22;
    if (page && request->word0 == INPUTD_SOURCE_MAGIC &&
        request->word1 == page->source_id &&
        request->word2 == page->generation && request->word3)
        status = dispatch_source_page(service, page);
    if (page) (void)pacha_munmap((void *)page, INPUTD_SOURCE_PAGE_BYTES);
    (void)pacha_fd_close(page_fd);
    const struct pacha_ipc_msg reply = {.word0 = INPUTD_SOURCE_MAGIC,
        .word1 = (uint64_t)(int64_t)status, .word3 = request->word3};
    int sent = pacha_ipc_reply(reply_fd, &reply);
    if (sent) {
        const struct pacha_ipc_msg failed = {0};
        (void)pacha_ipc_reply(reply_fd, &failed);
    }
    return sent ? sent : status;
}

static void close_received(
    const struct pacha_ipc_msg *request,
    const struct pacha_ipc_fd *fds,
    pacha_fd_t reply_fd,
    pacha_fd_t keep_fd)
{
    for (uint64_t i = 0; i < request->fd_count; i++) {
        const pacha_fd_t fd = (pacha_fd_t)fds[i].fd;
        if (fd >= 16 && fd != reply_fd && fd != keep_fd) (void)pacha_fd_close(fd);
    }
}

static int send_reply(
    pacha_fd_t reply_fd,
    void *page,
    const pacha_service_envelope_t *request_header,
    int64_t status,
    uint64_t result)
{
    pacha_service_reply_init(
        (pacha_service_envelope_t *)page,
        request_header,
        status,
        status < 0 ? PACHA_SERVICE_ERROR_INPUTD_INPUT : PACHA_SERVICE_ERROR_NONE,
        status < 0 ? 0 : result,
        0);
    const struct pacha_ipc_msg reply = {
        .word0 = PACHA_SERVICE_REPLY_MAGIC,
        .word1 = (uint64_t)status,
        .word2 = status < 0 ? 0 : result,
        .word3 = request_header->request_id,
    };
    const int reply_status = pacha_ipc_reply(reply_fd, &reply);
    if (reply_status) {
        const struct pacha_ipc_msg failed = {0};
        (void)pacha_ipc_reply(reply_fd, &failed);
    }
    return reply_status;
}

int inputd_service_send_boot_ready(inputd_service_t *service, int64_t status, uint64_t result)
{
    if (service == NULL || service->cfg == NULL || service->cfg->ready_channel_fd < 16)
        return -22;
    const struct pacha_ipc_msg ready = {
        .word0 = INPUTD_BOOT_READY_MAGIC,
        .word1 = (uint64_t)status,
        .word2 = status == 0 ? result : 0,
    };
    return pacha_ipc_send((pacha_fd_t)service->cfg->ready_channel_fd, &ready);
}

int inputd_service_dispatch(
    inputd_service_t *service,
    const struct pacha_ipc_msg *request,
    const struct pacha_ipc_fd *fds)
{
    if (service == NULL || request == NULL || fds == NULL || request->fd_count < 1)
        return reject_call(-22);
    const pacha_fd_t reply_fd = PACHA_IPC_REPLY_IMPLICIT;
    const pacha_fd_t page_fd = (pacha_fd_t)fds[0].fd;
    if (page_fd < 16 || page_fd == reply_fd) {
        close_received(request, fds, reply_fd, -1);
        return reject_call(-22);
    }
    void *page = pacha_mmap(page_fd, PACHA_SERVICE_PAGE_BYTES,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    if (page == NULL) {
        close_received(request, fds, reply_fd, -1);
        return reject_call(-5);
    }
    pacha_service_envelope_t header;
    memcpy(&header, page, sizeof(header));
    int64_t status = -22;
    uint64_t result = 0;
    pacha_fd_t keep_fd = -1;
    if (request->word0 == PACHA_SERVICE_REQUEST_MAGIC &&
        request->word3 == header.request_id &&
        pacha_service_request_is_valid(&header, INPUTD_SERVICE_ID)) {
        void *payload = (uint8_t *)page + PACHA_SERVICE_HEADER_BYTES;
        switch (header.op) {
        case INPUTD_OP_OPEN:
            if (header.payload_size >= sizeof(inputd_open_request_t) && request->fd_count == 3) {
                const inputd_open_request_t *open = payload;
                const pacha_fd_t notify_fd = request->fd_count >= 2 ? (pacha_fd_t)fds[1].fd : -1;
                struct inputd_event_ring *ring = pacha_mmap((pacha_fd_t)fds[2].fd,
                    INPUTD_RING_BYTES, PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
                status = ring ? inputd_input_open(open->event_index, open->flags, notify_fd, &result) : -22;
                if (status == 0) {
                    status = inputd_input_attach_ring(result, ring);
                    if (status == 0) keep_fd = notify_fd;
                }
                if (status != 0 && ring) (void)pacha_munmap(ring, INPUTD_RING_BYTES);
            } else {
                status = -22;
            }
            break;
        case INPUTD_OP_CLOSE:
            status = header.payload_size >= sizeof(inputd_handle_request_t) ?
                inputd_input_close(((inputd_handle_request_t *)payload)->handle) : -22;
            break;
        case INPUTD_OP_DUP:
            if (header.payload_size >= sizeof(inputd_handle_request_t)) {
                const pacha_fd_t notify_fd = request->fd_count >= 2 ?
                    (pacha_fd_t)fds[1].fd : -1;
                status = notify_fd >= 16 ? inputd_input_transfer_dup(
                    ((inputd_handle_request_t *)payload)->handle, notify_fd, &result) :
                    inputd_input_dup(
                        ((inputd_handle_request_t *)payload)->handle, &result);
                if (status == 0 && notify_fd >= 16) keep_fd = notify_fd;
            } else {
                status = -22;
            }
            break;
        case INPUTD_OP_IOCTL:
            status = header.payload_size >= sizeof(inputd_ioctl_request_t) ?
                inputd_input_ioctl(payload) : -22;
            if (header.payload_size >= sizeof(inputd_ioctl_request_t)) {
                const inputd_ioctl_request_t *ioctl_request = payload;
                if (status == 0) result = ioctl_request->result_size;
            }
            break;
        default:
            status = -95;
            break;
        }
    }
    close_received(request, fds, reply_fd, keep_fd);
    const int reply_status = send_reply(reply_fd, page, &header, status, result);
    (void)pacha_munmap(page, PACHA_SERVICE_PAGE_BYTES);
    return reply_status;
}
