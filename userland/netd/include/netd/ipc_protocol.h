#pragma once

#include <stdint.h>

#include "pacha/service_abi.h"

/* Reply word1 is 0 or a negative Linux errno. */

enum {
    NETD_OP_HELLO = 0u,
    NETD_OP_PAGE_ATTACH = 1u,
    NETD_OP_SOCKET = 2u,
    NETD_OP_CONNECT = 3u,
    NETD_OP_CLOSE = 4u,
    NETD_OP_SEND = 5u,
    NETD_OP_RECV = 6u,
    NETD_OP_POLL = 7u,
    NETD_OP_BIND = 8u,
    NETD_OP_LISTEN = 9u,
    NETD_OP_ACCEPT = 10u,
    NETD_OP_UEVENT_PUBLISH = 11u,
    NETD_OP_DUP = 12u,

    NETD_STATUS_STALE_ATTACHMENT = -116,

    NETD_AF_INET = 2,
    NETD_AF_NETLINK = 16,
    NETD_SOCK_STREAM = 1,
    NETD_SOCK_DGRAM = 2,
    NETD_SOCK_RAW = 3,
    NETD_IPPROTO_ICMP = 1,
    NETD_IPPROTO_TCP = 6,
    NETD_IPPROTO_UDP = 17,
    NETD_NETLINK_KOBJECT_UEVENT = 15,
    NETD_NETLINK_GENERIC = 16,

    NETD_UEVENT_DRM_CARD0 = 1,
    NETD_UEVENT_POWER_SUPPLY = 2,

    NETD_INPUT_CAP_KEYBOARD = 1u << 0,
    NETD_INPUT_CAP_RELATIVE = 1u << 1,
    NETD_INPUT_CAP_ABSOLUTE = 1u << 2,
    NETD_INPUT_CAP_TOUCHPAD = 1u << 3,

    NETD_PAGE_BYTES = 65536,
    NETD_IO_BYTES = NETD_PAGE_BYTES - 1024,
    NETD_TRANSFER_MAX_CAPABILITIES = 16,
    NETD_POLLIN = 0x0001,
    NETD_POLLOUT = 0x0004,
    NETD_POLLERR = 0x0008,
    NETD_POLLHUP = 0x0010,

};

/* Physical DRM card change. Low 32 bits carry segment:bus:devfn. */
#define NETD_UEVENT_DRM_PCI_TAG (UINT64_C(1) << 62)
static inline uint64_t netd_drm_hotplug_event(uint16_t segment, uint8_t bus, uint8_t devfn)
{
    return NETD_UEVENT_DRM_PCI_TAG | ((uint64_t)segment << 16) |
        ((uint64_t)bus << 8) | devfn;
}

#define NETD_UEVENT_INPUT_TAG (UINT64_C(1) << 63)
/* Action uses formerly reserved bits so the existing publish operation can
 * distinguish hotplug add/remove without a second endpoint or opcode. */
#define NETD_UEVENT_INPUT_RESERVED_MASK UINT64_C(0x7800000000000000)
#define NETD_UEVENT_INPUT_PLATFORM_TAG (UINT64_C(1) << 58)
#define NETD_UEVENT_INPUT_ACTION_SHIFT 56u
#define NETD_UEVENT_INPUT_CAPABILITIES_SHIFT 48u
#define NETD_UEVENT_INPUT_EVENT_INDEX_SHIFT 32u

typedef struct netd_input_uevent_descriptor {
    uint16_t segment;
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    uint8_t capabilities;
    uint16_t event_index;
    uint8_t action;
    uint8_t platform;
} netd_input_uevent_descriptor_t;

enum {
    NETD_UEVENT_CHANGE = 0,
    NETD_UEVENT_ADD = 1,
    NETD_UEVENT_REMOVE = 2,
};

static inline uint64_t netd_input_uevent_encode(netd_input_uevent_descriptor_t descriptor)
{
    const uint32_t bdf = descriptor.platform ? 0 :
        ((uint32_t)descriptor.segment << 16u) |
        ((uint32_t)descriptor.bus << 8u) |
        (((uint32_t)descriptor.device & 0x1fu) << 3u) |
        ((uint32_t)descriptor.function & 0x07u);
    return NETD_UEVENT_INPUT_TAG |
        (descriptor.platform ? NETD_UEVENT_INPUT_PLATFORM_TAG : 0) |
        ((uint64_t)(descriptor.action & 3u) << NETD_UEVENT_INPUT_ACTION_SHIFT) |
        ((uint64_t)descriptor.capabilities << NETD_UEVENT_INPUT_CAPABILITIES_SHIFT) |
        ((uint64_t)descriptor.event_index << NETD_UEVENT_INPUT_EVENT_INDEX_SHIFT) |
        bdf;
}

static inline int netd_input_uevent_decode(
    uint64_t encoded,
    netd_input_uevent_descriptor_t *out_descriptor)
{
    if (out_descriptor == 0 || (encoded & NETD_UEVENT_INPUT_TAG) == 0 ||
        (encoded & NETD_UEVENT_INPUT_RESERVED_MASK) != 0 ||
        ((encoded >> NETD_UEVENT_INPUT_ACTION_SHIFT) & 3u) > NETD_UEVENT_REMOVE)
        return 0;
    const uint32_t bdf = (uint32_t)encoded;
    out_descriptor->platform = !!(encoded & NETD_UEVENT_INPUT_PLATFORM_TAG);
    if (out_descriptor->platform && bdf) return 0;
    out_descriptor->segment = (uint16_t)(bdf >> 16u);
    out_descriptor->bus = (uint8_t)(bdf >> 8u);
    out_descriptor->device = (uint8_t)((bdf >> 3u) & 0x1fu);
    out_descriptor->function = (uint8_t)(bdf & 0x07u);
    out_descriptor->capabilities =
        (uint8_t)(encoded >> NETD_UEVENT_INPUT_CAPABILITIES_SHIFT);
    out_descriptor->event_index =
        (uint16_t)(encoded >> NETD_UEVENT_INPUT_EVENT_INDEX_SHIFT);
    out_descriptor->action =
        (uint8_t)((encoded >> NETD_UEVENT_INPUT_ACTION_SHIFT) & 3u);
    return 1;
}

typedef struct netd_socket {
    uint64_t domain;
    uint64_t type;
    uint64_t protocol;
    uint64_t flags;
    uint64_t reserved[4];
} netd_socket_t;


typedef struct netd_sockaddr_in {
    uint32_t addr_be;
    uint16_t port_be;
    uint16_t reserved0;
    uint64_t reserved1;
} netd_sockaddr_in_t;

typedef struct netd_connect {
    uint64_t handle;
    uint64_t flags;
    netd_sockaddr_in_t addr;
    uint64_t reserved[4];
} netd_connect_t;




enum netd_netlink_binding_operation {
    NETD_NETLINK_BIND_ADDRESS,
    NETD_NETLINK_JOIN_GROUP,
    NETD_NETLINK_LEAVE_GROUP,
};

typedef struct netd_netlink_bind {
    uint64_t handle;
    uint32_t pid;
    uint32_t groups;
    uint32_t operation;
    uint32_t group_number;
} netd_netlink_bind_t;

/* AF_INET server operations use the same socket handle as outbound TCP.
 * ACCEPT receives one notification capability for the new socket; on EAGAIN
 * netd retains nothing.  The peer address is written back into the page. */
typedef struct netd_inet_bind {
    uint64_t handle;
    netd_sockaddr_in_t addr;
    uint32_t reuseaddr;
    uint32_t reserved;
} netd_inet_bind_t;

typedef struct netd_listen {
    uint64_t handle;
    uint32_t backlog;
    uint32_t reserved;
} netd_listen_t;

typedef struct netd_accept {
    uint64_t handle;
    netd_sockaddr_in_t peer;
    netd_sockaddr_in_t local;
} netd_accept_t;


typedef struct netd_io {
    uint64_t handle;
    uint64_t length;
    uint64_t flags;
    netd_sockaddr_in_t addr;
    uint8_t data[NETD_IO_BYTES];
} netd_io_t;

/* NetD sets this receive-only bit on locally generated netlink replies and
 * device events from boot-authorized publishers. Never copied from send flags. */
#define NETD_NETLINK_RX_KERNEL (UINT64_C(1) << 63)

/* ARM may request one reusable doorbell. A result of one grants reuse. */
#define NETD_POLL_RETAIN_WATCH UINT64_C(1)

typedef struct netd_poll {
    uint64_t handle;
    uint32_t events;
    uint32_t revents;
    int32_t error;
    uint32_t reserved0;
    uint64_t reserved[5]; /* reserved[0]=1: return RO readiness VMO (NETLINK) */
} netd_poll_t;

_Static_assert(sizeof(netd_io_t) <= NETD_PAGE_BYTES,
    "netd io page layout");
