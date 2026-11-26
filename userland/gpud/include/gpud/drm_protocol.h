#pragma once

#include <stdint.h>

#include "pacha/service_abi.h"
#include "gpud/drm_kms_abi.h"
#include "gpud/drm_virtgpu_abi.h"
#include "gpud/drm_amdgpu_abi.h"
#include "gpud/drm_i915_abi.h"

enum {
    GPUD_DRM_SERVICE_ID = PACHA_SERVICE_ID_GPUD_DRM,

    GPUD_DRM_OP_HELLO = 0u,
    GPUD_DRM_OP_OPEN_NODE = 1u,
    GPUD_DRM_OP_HANDLE_CLOSE = 2u,
    GPUD_DRM_OP_HANDLE_DUP = 3u,
    GPUD_DRM_OP_HANDLE_IOCTL = 4u,
    GPUD_DRM_OP_HANDLE_MMAP = 5u,
    GPUD_DRM_OP_HANDLE_READ = 6u,
    GPUD_DRM_OP_HANDLE_POLL = 7u,
    GPUD_DRM_OP_PRIME_EXPORT = 8u,
    GPUD_DRM_OP_PRIME_IMPORT = 9u,
    GPUD_DRM_OP_PRIME_CPU_SYNC = 10u,
    GPUD_DRM_OP_PRIME_IMPORT_SYNC_FILE = 11u,
    GPUD_DRM_OP_PRIME_RELEASE = 12u,
    GPUD_DRM_OP_PRIME_ACQUIRE = 13u,

    GPUD_DRM_PAGE_BYTES = PACHA_SERVICE_PAGE_BYTES,
    GPUD_DRM_IOCTL_DATA_BYTES = 3072u,
    GPUD_DRM_EVENT_READ_BYTES = 512u,
    GPUD_DRM_VERSION_NAME_BYTES = 64u,
    GPUD_DRM_VERSION_DATE_BYTES = 32u,
    GPUD_DRM_VERSION_DESC_BYTES = 128u,
    GPUD_DRM_IOCTL_AUX_MAX_BYTES = 64u * 1024u * 1024u,

    /* FD order: page, optional aux, optional input, optional output, reply. */
    GPUD_DRM_IOCTL_FD_INPUT_WAIT = 1u << 0,
    GPUD_DRM_IOCTL_FD_OUTPUT_NOTIFY = 1u << 1,
    GPUD_DRM_IOCTL_FD_MASK = GPUD_DRM_IOCTL_FD_INPUT_WAIT |
        GPUD_DRM_IOCTL_FD_OUTPUT_NOTIFY,
};

typedef struct gpud_drm_open_request {
    uint64_t device_minor;
    uint64_t flags;
} gpud_drm_open_request_t;

typedef struct gpud_drm_handle_request {
    uint64_t handle;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
} gpud_drm_handle_request_t;

typedef struct gpud_drm_ioctl_request {
    uint64_t handle;
    uint64_t request;
    uint64_t arg_size;
    uint64_t data_size;
    uint64_t aux_size;
    uint32_t fd_flags;
    uint32_t reserved0;
    uint8_t data[GPUD_DRM_IOCTL_DATA_BYTES];
} gpud_drm_ioctl_request_t;

/* Small, pointer-free ioctl payloads fit in native IPC words; no VMO or client
 * capability is transferred. The kernel binds one-shot reply authority to the receiving thread.
 * Request: magic, DRM handle, ioctl number, up to eight argument bytes.
 * Reply: magic, signed status, echoed ioctl number, up to eight output bytes.
 * The reply capability correlates calls (including concurrent calls).
 * Large/translated payloads and ancillary FDs retain the page transport.
 * Both transports use the same DRM validation and execution below gpud. */
#define GPUD_DRM_INLINE_IOCTL_REQUEST_MAGIC UINT64_C(0x3151494d52444850)
#define GPUD_DRM_INLINE_IOCTL_REPLY_MAGIC UINT64_C(0x3150494d52444850)

/* Bind [control VMO, channel server end, optional auxiliary VMO] once on the public endpoint.
 * word1 is zero without the auxiliary VMO, otherwise its exact size below.
 * Both sides deploy together. A bound channel carries ordinary page requests
 * without the first VMO attachment; its capability identifies the mapping.
 * Ancillary FD order and payload validation are otherwise unchanged. */
#define GPUD_DRM_BIND_PAGE_REQUEST_MAGIC UINT64_C(0x3151424d52444850)
#define GPUD_DRM_BIND_PAGE_REPLY_MAGIC UINT64_C(0x3150424d52444850)

/* An idle-cache budget, not a transfer limit: larger payloads still carry a
 * temporary VMO. This avoids retaining an occasional multi-megabyte command
 * for every client while reusing the small buffers common in real drawing. */
#define GPUD_DRM_AUX_REUSE_BYTES (64u * 1024u)
#define GPUD_DRM_REQUEST_BOUND_AUX UINT64_C(1)

static inline int gpud_drm_ioctl_can_inline(const gpud_drm_ioctl_request_t *request)
{
    const uint64_t size = (request->request >> 16) & 0x3fffu;
    return request->request <= UINT32_MAX && size <= sizeof(uint64_t) &&
        request->arg_size == size && request->data_size == size &&
        !request->aux_size && !request->fd_flags && !request->reserved0;
}

typedef struct gpud_drm_mmap_request {
    uint64_t handle;
    uint64_t length;
    uint64_t prot;
    uint64_t flags;
    uint64_t offset;
} gpud_drm_mmap_request_t;

typedef struct gpud_drm_read_request {
    uint64_t handle;
    uint64_t capacity;
    uint64_t data_size;
    uint8_t data[GPUD_DRM_EVENT_READ_BYTES];
} gpud_drm_read_request_t;

/* Successful PRIME_EXPORT replies carry [VMO view, owner lease channel].
 * Both are mandatory: lease hangup recovers exports even after a client fault.
 * The lease also carries CALL authority for this object's CPU SYNC, plus
 * DUP/TRANSFER/SET_FLAGS for SCM_RIGHTS; CLOEXEC and INHERIT preserve lifetime.
 * LPR and gpud must be deployed together; one-FD replies are not supported. */
typedef struct gpud_drm_prime_export_request {
    uint64_t handle;
    uint32_t gem_handle;
    uint32_t flags;
} gpud_drm_prime_export_request_t;

typedef struct gpud_drm_prime_import_request {
    uint64_t handle;
    uint64_t token;
    uint64_t size;
    uint32_t flags;
    uint32_t reserved0;
} gpud_drm_prime_import_request_t;

/* Linux DMA_BUF_IOCTL_SYNC: flags are the full 64-bit UAPI value. Token
 * authority is scoped to the live PRIME export in this service generation.
 * This operation has no DRM-file handle: dma-bufs outlive their exporter. */
/* CPU sync is called only on the exported object's owner-lease endpoint.
 * The public DRM endpoint cannot authorize a caller from a numeric token.
 * Request words: magic/token/flags/0. Reply: magic/errno/token/flags.
 * Kernel reply authority correlates simultaneous calls on a shared endpoint. */
#define GPUD_DRM_PRIME_CPU_SYNC_REQUEST_MAGIC UINT64_C(0x4353514d52444850)
#define GPUD_DRM_PRIME_CPU_SYNC_REPLY_MAGIC UINT64_C(0x4353504d52444850)
#define GPUD_DRM_PRIME_OWNER_RIGHTS (PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_CALL | \
    PACHA_FD_RIGHT_DUP | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SET_FLAGS)

typedef struct gpud_drm_prime_cpu_sync_request {
    uint64_t token;
    uint64_t flags;
} gpud_drm_prime_cpu_sync_request_t;

static inline int gpud_drm_cpu_sync_flags_valid(uint64_t flags)
{
    return (flags & UINT64_C(3)) && !(flags & ~UINT64_C(7));
}

typedef struct gpud_drm_prime_token_request {
    uint64_t token;
} gpud_drm_prime_token_request_t;

typedef struct gpud_drm_version_wire {
    int32_t major;
    int32_t minor;
    int32_t patchlevel;
    uint32_t reserved0;
    uint64_t name_capacity;
    uint64_t date_capacity;
    uint64_t desc_capacity;
    uint64_t name_length;
    uint64_t date_length;
    uint64_t desc_length;
    char name[GPUD_DRM_VERSION_NAME_BYTES];
    char date[GPUD_DRM_VERSION_DATE_BYTES];
    char desc[GPUD_DRM_VERSION_DESC_BYTES];
} gpud_drm_version_wire_t;

_Static_assert(sizeof(gpud_drm_open_request_t) == 16, "gpud_drm_open_request size");
_Static_assert(sizeof(gpud_drm_mode_atomic_wire_t) <= GPUD_DRM_IOCTL_DATA_BYTES,
    "Atomic modeset snapshot must fit in DRM ioctl IPC data");
_Static_assert(sizeof(gpud_drm_kms_connector_wire_t) <= GPUD_DRM_IOCTL_DATA_BYTES,
    "DRM connector wire must fit in an ioctl page");
_Static_assert(sizeof(gpud_drm_handle_request_t) == 32, "gpud_drm_handle_request size");
_Static_assert(sizeof(gpud_drm_ioctl_request_t) == 3120, "gpud_drm_ioctl_request size");
_Static_assert(sizeof(gpud_drm_mmap_request_t) == 40, "gpud_drm_mmap_request size");
_Static_assert(sizeof(gpud_drm_read_request_t) == 536, "gpud_drm_read_request size");
_Static_assert(sizeof(gpud_drm_prime_export_request_t) == 16, "gpud_drm_prime_export_request size");
_Static_assert(sizeof(gpud_drm_prime_import_request_t) == 32, "gpud_drm_prime_import_request size");
_Static_assert(sizeof(gpud_drm_prime_token_request_t) == 8, "gpud_drm_prime_token_request size");
_Static_assert(sizeof(gpud_drm_version_wire_t) == 288, "gpud_drm_version_wire size");
