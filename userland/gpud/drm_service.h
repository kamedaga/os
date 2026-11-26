#include <pacha/abi.h>
/* SPDX-License-Identifier: MIT */
#ifndef PACHA_GPUD_DRM_SERVICE_H
#define PACHA_GPUD_DRM_SERVICE_H

#include "drm_files.h"
#include "drm_translate.h"
#include "gpu_rpc.h"
#include "ready.h"
#include "index.h"
#include "../../kobox2/linux-sandbox/kobox/boot/drm_limits.h"

struct gpud_drm_watch {
    uint64_t handle, device_minor;
    pacha_fd_t fd;
    struct gpud_ready_source *source;
    unsigned int transferred, submit_reported, modeset_reported;
    unsigned int dirty_probe_reported, dirty_update_reported;
};

enum {
    GPUD_DRM_MAPPINGS_MAX = KOBOX_DRM_MAPPING_LIMIT,
    GPUD_DRM_PRIMES_MAX = KOBOX_DRM_PRIME_LIMIT,
    /* Mapping and PRIME pools are independent. Allow a reference per object
     * plus a handoff reference while fork/exec transfers ownership. */
    GPUD_DRM_OBJECT_LEASES_MAX =
        2 * (GPUD_DRM_MAPPINGS_MAX + GPUD_DRM_PRIMES_MAX),
    GPUD_DRM_WAIT_SOURCES_MAX =
        GPUD_DRM_REFERENCES_MAX + GPUD_DRM_OBJECT_LEASES_MAX,
    GPUD_DRM_EVENT_BACKLOG_BYTES = 4096,
};

struct gpud_drm_mapping {
    uint64_t id, exchange, handle, length;
    uint32_t rights, cache_policy, gem_handle, cache_kind;
    pacha_fd_t view_fd;
    unsigned int owner_closed, lease_count, gem_next, closed_next, closed_queued, free_next;
};

struct gpud_drm_object_lease;
struct gpud_drm_prime {
    uint64_t token, length;
    struct gpud_drm_object_lease *owner_lease;
    pacha_fd_t view_fd;
    uint32_t cpu_rights;
    unsigned lease_count;
    unsigned int owner_closed;
};

struct gpud_drm_object_lease {
    uint64_t object_id;
    pacha_fd_t fd;
    unsigned int prime_owner;
    /* Snapshot from the same generation-owner poll that reaps hangups. */
    unsigned int readable, free_next;
    struct gpud_ready_source *source;
    struct gpud_drm_object_lease *ready_next;
};

struct gpud_drm_event_buffer {
    uint64_t handle;
    size_t bytes;
    unsigned char data[GPUD_DRM_EVENT_BACKLOG_BYTES];
};

struct gpud_drm_connection {
    struct gpud_drm_connection *next, *ready_next;
    struct gpud_ready_source *source;
    void *page;
    pacha_fd_t fd;
    unsigned ready;
    void *aux;
};

/* filed supplies one process-lifetime endpoint. Each OPEN/DUP transfers a
 * notification capability that owns one frontend reference; request payloads
 * never supply lifetime authority. Call only after sandbox READY and channel
 * binding. No Linux ABI enters the sandbox. */
struct gpud_drm_service {
    struct gpud_drm_files files;
    struct gpud_gpu_rpc gpu;
    uint32_t profile_kind;
    pacha_fd_t hotplug_fd, netd_fd;
    uint64_t hotplug_device;
    pacha_fd_t backlight_fd;
    int backlight_ready;
    pacha_fd_t log_endpoint_fd;
    uint64_t backend_client, correlation, event_sequence;
    /* Linux DRM grants the first primary open master implicitly. Track the
     * owning frontend file so DROP/SET and last-close follow that lifetime. */
    uint64_t master_handle;
    /* Keep legacy and atomic display APIs distinct for one master tenure.
     * The Linux DRM driver validates each commit, including TEST_ONLY; a
     * previously tested property snapshot cannot authorize later flips. */
    uint32_t kms_session_mode;
    uint64_t resource_creates, gem_closes, exec_submits;
    /* Set only after a typed driver reply with defined error-path outputs. */
    unsigned ioctl_reply_on_error, reply_attempted;
    /* Bound startup diagnostics per generation, not per client, so a busy
     * renderer cannot turn the shared RAM log into a frame-by-frame trace. */
    unsigned int startup_requests_logged, active_request_sequence;
    /* Requests are serialized by this generation owner. Keep the admitted
     * command and transfer snapshots out of the call stack: reply validation
     * re-encodes the request and otherwise nests both large translations. */
    struct {
        struct gpud_drm_translation translation;
        unsigned char request[KB2_PROTOCOL_MESSAGE_ENVELOPE_SIZE + GPUD_DRM_COMMAND_BYTES];
        unsigned char reply[GPUD_GPU_CHANNEL_PAGE], output[GPUD_GPU_CHANNEL_PAGE];
    } ioctl_workspace;
    struct gpud_drm_pending_fence *fences;
    struct gpud_drm_connection *connections, *next_connection;
    struct gpud_ready *ready;
    struct gpud_drm_connection *connection_ready_head, *connection_ready_tail;
    struct gpud_drm_object_lease *prime_ready_head, *prime_ready_tail;
    struct gpud_index_entry mapping_index[2 * GPUD_DRM_MAPPINGS_MAX];
    struct gpud_index_entry gem_index[2 * GPUD_DRM_MAPPINGS_MAX];
    uint32_t closed_head, closed_tail, mapping_free_head, lease_free_head;
    struct pacha_pollfd *pollfds;
    size_t poll_capacity;
    unsigned prefer_connection, prefer_prime, prime_cursor;
    size_t mapping_high_water;
    struct gpud_drm_watch watches[GPUD_DRM_REFERENCES_MAX];
    struct gpud_drm_mapping mappings[GPUD_DRM_MAPPINGS_MAX];
    struct gpud_drm_prime primes[GPUD_DRM_PRIMES_MAX];
    struct gpud_drm_object_lease object_leases[GPUD_DRM_OBJECT_LEASES_MAX];
    struct gpud_drm_event_buffer events[GPUD_DRM_FILES_MAX];
    /* Received capabilities and mappings remain owned here if cleanup fails.
     * The launch owner must retire the process, not reuse failed state. */
    struct ph_ipc_packet received;
    void *page;
    void *request_aux;
    pacha_fd_t endpoint_fd;
    /* Sole in-flight reply transfer, retained through failed observer cleanup. */
    pacha_fd_t pending_transfer_client_fd;
    int error;
};

/* Binds this generation to filed's process-lifetime DRM endpoint. The
 * endpoint is borrowed so a replacement generation can bind it again. */
int gpud_drm_service_bind(struct gpud_drm_service *service, pacha_fd_t endpoint_fd);
/* The owner applies the current readiness snapshot before receive. This
 * receives and replies to one LPR native IPC_CALL. -EAGAIN means no
 * request; other errors stop the service. A Linux operation error is sent in
 * the reply, not returned here. CLOSE waits for the real backend completion. */
int gpud_drm_service_receive(struct gpud_drm_service *service, int public_readable);
/* Owner-only optional instrumentation: disabled until runtime trace control,
 * bounded sampling, explicit disarm. Builds without it are no-ops. No wire extension. */
void gpud_drm_service_profile_arm(pacha_fd_t log_fd);
void gpud_drm_service_profile_disarm(void);
int gpud_drm_profile_enabled(void);
int gpud_drm_service_stop_ready(struct gpud_drm_service *);
/* While an optional physical GPU is armed but not probed, the public node
 * must answer clients instead of leaving an IPC_CALL waiting indefinitely. */
int gpud_drm_service_reject_unavailable(pacha_fd_t endpoint_fd);
/* Drain completed sandbox event-lane messages into the handle-local backlog
 * and signal the original LPR notification channel on empty->nonempty. */
int gpud_drm_service_pump_events(struct gpud_drm_service *service);
/* Transfer leases and the original open notification each own one frontend
 * reference. HANGUP drops only that reference and closes the backend session
 * synchronously when it was the last one. */
int gpud_drm_service_reap_hangups(struct gpud_drm_service *service);
/* Generation retirement revokes every exported view and closes all lease
 * endpoints. The stopped sandbox already quiesced its Linux mapping ledger. */
int gpud_drm_service_retire_mappings(struct gpud_drm_service *service);
/* Apply the exact pollfds snapshot from this owner turn before dispatch. */
int gpud_drm_service_apply_readiness(struct gpud_drm_service *,
    const struct pacha_pollfd *, size_t);
int gpud_drm_service_reap_notifications(struct gpud_drm_service *);
/* Returns the full required count even when capacity is smaller. */
size_t gpud_drm_service_pollfds(const struct gpud_drm_service *service,
    struct pacha_pollfd *fds, size_t capacity);
int gpud_drm_service_reserve_pollfds(struct gpud_drm_service *service, size_t extra);

#endif
