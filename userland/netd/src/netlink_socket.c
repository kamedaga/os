#include "netlink_socket.h"
#include "libuinet_backend.h"
#include "kobox2_nic.h"
#include <pacha/readiness.h>

#include "pacha/abi.h"
#include "pacha/ipc.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NETD_NETLINK_HANDLE_BIT (1ull << 62)
#define NETD_NETLINK_MAX 16u
#define NETD_NETLINK_QUEUE_CAPACITY 16u
#define NETD_NETLINK_MESSAGE_BYTES 2048u

typedef struct netd_netlink_message {
    uint16_t length;
    uint32_t group;
    uint8_t data[NETD_NETLINK_MESSAGE_BYTES];
} netd_netlink_message_t;

struct netd_netlink_watch {
    struct netd_netlink_watch *next;
    pacha_fd_t fd;
    int retained;
};
struct wireless_datagram {
    struct wireless_datagram *next;
    size_t length;
    uint8_t bytes[];
};

static void free_datagrams(struct wireless_datagram *part)
{
    while (part) {
        struct wireless_datagram *next = part->next;
        free(part);
        part = next;
    }
}
typedef struct netd_netlink_socket_state {
    uint64_t handle;
    uint32_t refs;
    uint32_t protocol;
    uint32_t pid;
    uint32_t groups;
    uint8_t bound;
    uint8_t notify_pending;
    uint8_t overrun;
    uint16_t queue_head;
    uint16_t queue_len;
    pacha_fd_t notify_fd;
    pacha_fd_t readiness_fd;
    struct pacha_readiness *readiness;
    struct netd_netlink_watch *watches;
    struct wireless_datagram *wireless[NETD_NETLINK_QUEUE_CAPACITY];
    netd_netlink_message_t queue[NETD_NETLINK_QUEUE_CAPACITY];
} netd_netlink_socket_state_t;

static netd_netlink_socket_state_t sockets[NETD_NETLINK_MAX];
static uint64_t next_handle;

int netd_netlink_socket_is_handle(uint64_t handle)
{
    return (handle & NETD_NETLINK_HANDLE_BIT) != 0 && (handle >> 63) == 0;
}

static netd_netlink_socket_state_t *find_socket(uint64_t handle)
{
    for (unsigned i = 0; i < NETD_NETLINK_MAX; i++)
        if (sockets[i].handle == handle) return &sockets[i];
    return NULL;
}

static void destroy_socket(netd_netlink_socket_state_t *socket)
{
    if (socket == NULL) return;
    for (size_t i = 0; i < NETD_NETLINK_QUEUE_CAPACITY; ++i) free_datagrams(socket->wireless[i]);
    while (socket->watches) {
        struct netd_netlink_watch *watch=socket->watches;
        socket->watches=watch->next;
        (void)pacha_fd_close(watch->fd);free(watch);
    }
    if (socket->readiness) (void)pacha_munmap(socket->readiness, PACHA_READINESS_BYTES);
    if (socket->readiness_fd >= 16) (void)pacha_fd_close(socket->readiness_fd);
    if (socket->notify_fd >= 16) (void)pacha_fd_close(socket->notify_fd);
    memset(socket, 0, sizeof(*socket));
}

int netd_netlink_socket_collect_wait_sources(struct pacha_service_wait_set *wait_set)
{
    if (wait_set == NULL) return -22;
    for (unsigned i = 0; i < NETD_NETLINK_MAX; i++) {
        const netd_netlink_socket_state_t *socket = &sockets[i];
        if (socket->handle == 0 || socket->notify_fd < 16) continue;
        for (const struct netd_netlink_watch *w=socket->watches;w;w=w->next)
            if (pacha_service_wait_add(wait_set,w->fd,PACHA_FD_EVENT_HANGUP)) return -24;
        if (pacha_service_wait_add(
                wait_set, socket->notify_fd, PACHA_FD_EVENT_HANGUP) != 0)
            return -24;
    }
    return 0;
}

void netd_netlink_socket_reap_hangups(
    const struct pacha_service_wait_set *wait_set)
{
    for (unsigned i = 0; i < NETD_NETLINK_MAX; i++) {
        netd_netlink_socket_state_t *socket = &sockets[i];
        if (socket->handle == 0 || socket->notify_fd < 16) continue;
        struct netd_netlink_watch **cursor=&socket->watches;
        while (*cursor) {
            struct netd_netlink_watch *watch=*cursor;
            if (!(pacha_service_wait_revents(wait_set,watch->fd)&PACHA_FD_EVENT_HANGUP)) {
                cursor=&watch->next;continue;
            }
            *cursor=watch->next;(void)pacha_fd_close(watch->fd);free(watch);
        }
        if ((pacha_service_wait_revents(wait_set, socket->notify_fd) &
             PACHA_FD_EVENT_HANGUP) == 0) continue;
        const uint64_t handle = socket->handle;
        destroy_socket(socket);
        printf("[netd] netlink_orphan_reap handle=%llu\n",
            (unsigned long long)handle);
    }
}

static int notify(netd_netlink_socket_state_t *socket, uint32_t events)
{
    if (socket && socket->readiness) {
        __atomic_store_n(&socket->readiness->names,
            socket->pid | ((uint64_t)socket->groups<<32),__ATOMIC_RELEASE);
        uint32_t ready = socket->queue_len ? NETD_POLLIN : 0;
        if (socket->protocol != NETD_NETLINK_KOBJECT_UEVENT && socket->queue_len < NETD_NETLINK_QUEUE_CAPACITY) ready |= NETD_POLLOUT;
        /* A queue operation can introduce a new edge while the level stays
         * readable. Publish before the sticky notification, even if coalesced. */
        pacha_readiness_publish_events(socket->readiness, ready, events);
    }
    if (socket) for (struct netd_netlink_watch *w=socket->watches;w;w=w->next) {
        const struct pacha_ipc_msg wake={.word0=UINT64_C(0x554556454e545244)};
        (void)pacha_ipc_send(w->fd,&wake);
    }
    if (socket == NULL || socket->notify_fd < 16 || socket->notify_pending || socket->queue_len == 0)
        return 0;
    const struct pacha_ipc_msg message = {
        .word0 = 0x554556454e545244ull,
        .word1 = socket->queue_len,
    };
    const int status = pacha_ipc_send(socket->notify_fd, &message);
    if (status == 0) socket->notify_pending = 1;
    return status;
}

int netd_netlink_socket_open(uint64_t type, uint64_t protocol, pacha_fd_t notify_fd, uint64_t *out_handle)
{
    if (out_handle == NULL || notify_fd < 16 ||
        (type != NETD_SOCK_DGRAM && type != NETD_SOCK_RAW) ||
        (protocol != 0 && protocol != NETD_NETLINK_GENERIC && protocol != NETD_NETLINK_KOBJECT_UEVENT)) return -93;
    for (unsigned i = 0; i < NETD_NETLINK_MAX; i++) {
        if (sockets[i].handle != 0) continue;
        memset(&sockets[i], 0, sizeof(sockets[i]));
        sockets[i].handle = NETD_NETLINK_HANDLE_BIT | ++next_handle;
        sockets[i].refs = 1;
        sockets[i].protocol = (uint32_t)protocol;
        sockets[i].notify_fd = notify_fd;
        *out_handle = sockets[i].handle;
        return 0;
    }
    return -24;
}

int netd_netlink_socket_dup(uint64_t handle)
{
    netd_netlink_socket_state_t *socket = find_socket(handle);
    if (socket == NULL) return -9;
    if (socket->refs == UINT32_MAX) return -75;
    socket->refs++;
    return 0;
}

int netd_netlink_socket_bind(netd_netlink_bind_t *request)
{
    netd_netlink_socket_state_t *socket = request ? find_socket(request->handle) : NULL;
    if (socket == NULL) return -9;
    if (request->operation != NETD_NETLINK_BIND_ADDRESS) {
        uint32_t group = request->group_number;
        if (!group || group > 32) return -EINVAL;
        uint32_t mask = UINT32_C(1) << (group - 1);
        switch (request->operation) {
        case NETD_NETLINK_JOIN_GROUP: socket->groups |= mask; break;
        case NETD_NETLINK_LEAVE_GROUP: socket->groups &= ~mask; break;
        default: return -EINVAL;
        }
        request->groups = socket->groups;
        if (socket->readiness)
            __atomic_store_n(&socket->readiness->names,
                socket->pid | ((uint64_t)socket->groups << 32), __ATOMIC_RELEASE);
        return 0;
    }
    if (socket->bound) return -22;
    uint32_t pid = request->pid;
    if (socket->protocol != NETD_NETLINK_KOBJECT_UEVENT) {
        /* Port IDs occupy a namespace per protocol, not per process. */
        for (;;) {
            if (!pid) pid = 1;
            unsigned i;
            for (i = 0; i < NETD_NETLINK_MAX; ++i)
                if (sockets[i].handle && sockets[i].protocol == socket->protocol &&
                    sockets[i].bound && sockets[i].pid == pid) break;
            if (i == NETD_NETLINK_MAX) break;
            if (request->pid) return -98;
            ++pid;
        }
    }
    socket->pid = request->pid = pid;
    socket->groups = request->groups;
    socket->bound = 1;
    if(socket->readiness) __atomic_store_n(&socket->readiness->names,
        socket->pid | ((uint64_t)socket->groups<<32),__ATOMIC_RELEASE);
    return 0;
}

int netd_netlink_socket_recv(netd_io_t *request, size_t capacity, size_t *out_received)
{
    if (request == NULL || out_received == NULL) return -9;
    netd_netlink_socket_state_t *socket = find_socket(request->handle);
    if (socket == NULL) return -9;
    if (socket->overrun) {
        socket->overrun = 0;
        *out_received = 0;
        return -ENOBUFS;
    }
    if (socket->queue_len == 0) {
        *out_received = 0;
        return -11;
    }
    netd_netlink_message_t *message = &socket->queue[socket->queue_head];
    const uint64_t flags = request->flags;
    if (capacity > NETD_IO_BYTES) capacity = NETD_IO_BYTES;
    struct wireless_datagram **parts = &socket->wireless[socket->queue_head];
    struct wireless_datagram *part = *parts;
    size_t length = part ? part->length : message->length;
    size_t copied = capacity < length ? capacity : length;
    memcpy(request->data, part ? part->bytes : message->data, copied);
    request->flags = copied < length ? 0x20 : 0;
    request->flags |= NETD_NETLINK_RX_KERNEL;
    memset(&request->addr, 0, sizeof(request->addr));
    if (socket->protocol == 0) request->addr.addr_be = message->group;
    *out_received = (flags & 0x20) ? length : copied;
    if (!(flags & 2)) {
        if (part) {
            *parts = part->next;
            free(part);
        }
        if (!*parts) {
            socket->queue_head = (uint16_t)((socket->queue_head + 1u) % NETD_NETLINK_QUEUE_CAPACITY);
            socket->queue_len--;
        }
        socket->notify_pending = 0;
        (void)notify(socket, 0);
    }
    return 0;
}

int netd_netlink_socket_poll(uint64_t handle, uint32_t events, uint32_t *out_revents, int32_t *out_error)
{
    netd_netlink_socket_state_t *socket = find_socket(handle);
    if (socket == NULL || out_revents == NULL || out_error == NULL) return -9;
    *out_revents = socket->queue_len != 0 && (events & NETD_POLLIN) != 0 ? NETD_POLLIN : 0;
    if (socket->protocol != NETD_NETLINK_KOBJECT_UEVENT && socket->queue_len < NETD_NETLINK_QUEUE_CAPACITY)
        *out_revents |= events & NETD_POLLOUT;
    *out_error = 0;
    return 0;
}

int netd_netlink_socket_close(uint64_t handle)
{
    netd_netlink_socket_state_t *socket = find_socket(handle);
    if (socket == NULL) return -9;
    if (socket->refs > 1) {
        socket->refs--;
        return 0;
    }
    destroy_socket(socket);
    return 0;
}

typedef struct netd_device_fields {
    char path[256];
    char subsystem[32];
    char devname[128];
    char pci_slot_name[64];
    char input_minor[24];
    uint8_t drm_hotplug;
    uint8_t input_capabilities;
    uint8_t input;
    uint8_t action;
} netd_device_fields_t;

static int format_fits(int written, size_t capacity)
{
    return written >= 0 && (size_t)written < capacity;
}

static int device_fields(uint64_t device, netd_device_fields_t *out)
{
    if (out == NULL) return -22;
    memset(out, 0, sizeof(*out));
    if ((device & ~UINT64_C(0xffffffff)) == NETD_UEVENT_DRM_PCI_TAG) {
        unsigned segment = (device >> 16) & 0xffff, bus = (device >> 8) & 0xff;
        snprintf(out->path, sizeof(out->path), "/devices/pci%04x:%02x/%04x:%02x:%02x.%u/drm/card0",
            segment, bus, segment, bus, (unsigned)(device >> 3) & 31, (unsigned)device & 7);
        strcpy(out->subsystem, "drm");
        strcpy(out->devname, "dri/card0");
        out->drm_hotplug = 1;
        return 0;
    }
    if (device == NETD_UEVENT_DRM_CARD0) {
        if (!format_fits(snprintf(out->path, sizeof(out->path),
                "/devices/pci0000:00/0000:00:03.0/virtio1/drm/card0"),
                sizeof(out->path)) ||
            !format_fits(snprintf(out->subsystem, sizeof(out->subsystem), "drm"),
                sizeof(out->subsystem)) ||
            !format_fits(snprintf(out->devname, sizeof(out->devname), "dri/card0"),
                sizeof(out->devname)))
            return -22;
        return 0;
    }

    netd_input_uevent_descriptor_t descriptor;
    if (!netd_input_uevent_decode(device, &descriptor)) return -22;
    if (!format_fits(snprintf(out->path, sizeof(out->path),
            "/devices/virtual/input/input%u/event%u",
            (unsigned)descriptor.event_index, (unsigned)descriptor.event_index),
            sizeof(out->path)) ||
        !format_fits(snprintf(out->subsystem, sizeof(out->subsystem), "input"),
            sizeof(out->subsystem)) ||
        !format_fits(snprintf(out->devname, sizeof(out->devname),
            "input/event%u", (unsigned)descriptor.event_index),
            sizeof(out->devname)) ||
        !format_fits(snprintf(out->pci_slot_name, sizeof(out->pci_slot_name),
            "PACHA_PCI_SLOT_NAME=%04x:%02x:%02x.%u",
            descriptor.segment, descriptor.bus, descriptor.device,
            descriptor.function), sizeof(out->pci_slot_name)))
        return -22;
    if (descriptor.platform)
        out->pci_slot_name[0] = 0;
    /* libudev keys evdev devices by dev_t. Without both fields eudevd
     * updates +input:eventN while libinput opens the c13:<minor> record. */
    snprintf(out->input_minor, sizeof(out->input_minor), "MINOR=%u",
        64u + descriptor.event_index);
    out->input_capabilities = descriptor.capabilities;
    out->input = 1;
    out->action = descriptor.action;
    return 0;
}

static size_t append_field(uint8_t *dst, size_t capacity, size_t offset, const char *field)
{
    const size_t length = strlen(field) + 1u;
    if (offset > capacity || length > capacity - offset) return capacity + 1u;
    memcpy(dst + offset, field, length);
    return offset + length;
}

static int publish_fields(uint64_t device, netd_device_fields_t fields, const char *supply)
{
    static uint64_t sequence;
    char header[256], action[32], devpath[320], subsystem_field[64], devname_field[128], seqnum[64];
    const char *event_action = fields.action == NETD_UEVENT_ADD ? "add" :
        fields.action == NETD_UEVENT_REMOVE ? "remove" : "change";
    snprintf(header, sizeof(header), "%s@%s", event_action, fields.path);
    snprintf(action, sizeof(action), "ACTION=%s", event_action);
    snprintf(devpath, sizeof(devpath), "DEVPATH=%s", fields.path);
    snprintf(subsystem_field, sizeof(subsystem_field), "SUBSYSTEM=%s", fields.subsystem);
    if (supply)
        snprintf(devname_field, sizeof(devname_field), "POWER_SUPPLY_NAME=%s", supply);
    else
        snprintf(devname_field, sizeof(devname_field), "DEVNAME=%s", fields.devname);
    snprintf(seqnum, sizeof(seqnum), "SEQNUM=%llu", (unsigned long long)++sequence);

    unsigned delivered = 0;
    for (unsigned i = 0; i < NETD_NETLINK_MAX; i++) {
        netd_netlink_socket_state_t *socket = &sockets[i];
        if (socket->handle == 0 || socket->protocol != NETD_NETLINK_KOBJECT_UEVENT ||
            !socket->bound || socket->groups == 0 ||
            socket->queue_len >= NETD_NETLINK_QUEUE_CAPACITY) continue;
        const unsigned tail = (socket->queue_head + socket->queue_len) % NETD_NETLINK_QUEUE_CAPACITY;
        netd_netlink_message_t *message = &socket->queue[tail];
        size_t length = 0;
        length = append_field(message->data, sizeof(message->data), length, header);
        length = append_field(message->data, sizeof(message->data), length, action);
        length = append_field(message->data, sizeof(message->data), length, devpath);
        length = append_field(message->data, sizeof(message->data), length, subsystem_field);
        length = append_field(message->data, sizeof(message->data), length, devname_field);
        if (fields.drm_hotplug) {
            length = append_field(message->data, sizeof(message->data), length, "MAJOR=226");
            length = append_field(message->data, sizeof(message->data), length, "MINOR=0");
            length = append_field(message->data, sizeof(message->data), length, "DEVTYPE=drm_minor");
            length = append_field(message->data, sizeof(message->data), length, "HOTPLUG=1");
        }
        if (fields.input) {
            length = append_field(message->data, sizeof(message->data), length, "MAJOR=13");
            length = append_field(message->data, sizeof(message->data), length, fields.input_minor);
            length = append_field(message->data, sizeof(message->data), length, "ID_INPUT=1");
            if ((fields.input_capabilities & NETD_INPUT_CAP_KEYBOARD) != 0)
                length = append_field(message->data, sizeof(message->data), length,
                    "ID_INPUT_KEYBOARD=1");
            if (fields.input_capabilities & NETD_INPUT_CAP_TOUCHPAD)
                length = append_field(message->data, sizeof(message->data), length,
                    "ID_INPUT_TOUCHPAD=1");
            else if ((fields.input_capabilities &
                    (NETD_INPUT_CAP_RELATIVE | NETD_INPUT_CAP_ABSOLUTE)) != 0)
                length = append_field(message->data, sizeof(message->data), length,
                    "ID_INPUT_MOUSE=1");
            if (fields.pci_slot_name[0])
                length = append_field(message->data, sizeof(message->data), length,
                    fields.pci_slot_name);
        }
        length = append_field(message->data, sizeof(message->data), length, seqnum);
        /* append_field already terminated the last property. sd-device
         * treats an additional NUL as an invalid empty property. */
        if (length > sizeof(message->data)) continue;
        message->length = (uint16_t)length;
        socket->queue_len++;
        (void)notify(socket, NETD_POLLIN);
        delivered++;
    }
    printf("[netd] uevent device=%llu action=%s subscribers=%u\n",
        (unsigned long long)device, event_action, delivered);
    return 0;
}

int netd_netlink_publish_device(uint64_t device)
{
    netd_device_fields_t fields;
    int status = device_fields(device, &fields);
    return status ? status : publish_fields(device, fields, NULL);
}

int netd_netlink_publish_supply(pacha_fd_t fd)
{
    /* Linux power_supply_uevent puts the supply name first. Snapshot it
     * before validating it: the sender owns the backing page. */
    const char *page = pacha_mmap(fd, 4096, PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
    if (!page) return -22;
    char record[sizeof("POWER_SUPPLY_NAME=") + 63];
    memcpy(record, page, sizeof(record));
    pacha_munmap((void *)page, 4096);
    const char prefix[] = "POWER_SUPPLY_NAME=";
    const char *name = record + sizeof(prefix) - 1;
    if (memcmp(record, prefix, sizeof(prefix)-1) || !*name ||
        !memchr(name, 0, sizeof(record) - (sizeof(prefix)-1))) return -22;
    for (const char *c = name; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-') return -22;
    netd_device_fields_t fields = { .subsystem = "power_supply" };
    snprintf(fields.path, sizeof(fields.path), "/devices/virtual/power_supply/%s", name);
    return publish_fields(NETD_UEVENT_POWER_SUPPLY, fields, name);
}

/* Linux netlink wire records, independent of the host's headers. */
struct route_header {
    uint32_t length;
    uint16_t type, flags;
    uint32_t sequence, pid;
};
struct route_link {
    uint8_t family, pad;
    uint16_t type;
    int32_t index;
    uint32_t flags, change;
};
struct route_address {
    uint8_t family, prefix, flags, scope;
    uint32_t index;
};

static void route_attribute(netd_netlink_message_t *message, uint16_t type,
    const void *data, uint16_t size)
{
    uint16_t header[2] = {(uint16_t)(4 + size), type};
    size_t length = (4u + size + 3u) & ~3u;
    /* All callers use fixed, small attributes; the packet starts zeroed. */
    memcpy(message->data + message->length, header, 4);
    memcpy(message->data + message->length + 4, data, size);
    message->length += (uint16_t)length;
}

static void route_record(netd_netlink_message_t *message, uint16_t type,
    const struct route_header *request, uint32_t pid,
    const void *body, size_t size)
{
    memset(message, 0, sizeof(*message));
    struct route_header header = {16 + (uint32_t)size, type, 2,
        request->sequence, pid};
    memcpy(message->data, &header, 16);
    if (size) memcpy(message->data + 16, body, size);
    message->length = (uint16_t)header.length;
}

/* RTM_NEWROUTE for the connected IPv4 subnet and optional default gateway
 * installed by netd_libuinet_configure_ipv4/configure_default_route. */
static void ipv4_route(netd_netlink_message_t *message, const struct route_header *request,
    const struct netd_interface_snapshot *snapshot, uint8_t prefix, int via_gateway)
{
    size_t start = message->length;
    struct route_header header = {0, 24, 2, request->sequence, 0};
    struct {
        uint8_t family, dst_length, src_length, tos, table, protocol, scope, type;
        uint32_t flags;
    } body = {2, via_gateway ? 0 : prefix, 0, 0, 254, via_gateway ? 3 : 2,
        via_gateway ? 0 : 253, 1, 0};
    memcpy(message->data + start, &header, sizeof(header));
    message->length += sizeof(header);
    memcpy(message->data + message->length, &body, sizeof(body));
    message->length += sizeof(body);
    const uint32_t index = 1;
    route_attribute(message, 4, &index, sizeof(index));
    if (via_gateway) {
        route_attribute(message, 5, snapshot->gateway, 4);
    } else {
        uint8_t destination[4];
        for (unsigned i = 0; i < 4; ++i) destination[i] = snapshot->address[i] & snapshot->netmask[i];
        route_attribute(message, 1, destination, 4);
        route_attribute(message, 7, snapshot->address, 4);
    }
    header.length = message->length - start;
    memcpy(message->data + start, &header, sizeof(header));
}

enum {
    CTRL_ID = 16, CTRL_GETFAMILY = 3, CTRL_NEWFAMILY = 1,
    FAMILY_ID = 1, FAMILY_NAME = 2, VERSION = 3, HDRSIZE = 4,
    MAXATTR = 5, MCAST_GROUPS = 7,
};

/* Keep the family ID and group numbers assigned by cfg80211. The hosted
 * controller's operation list describes privileges in its own namespace and
 * is not a list of operations available through netd. */
static int wireless_family(const struct route_header *request, uint16_t filter_id,
    int dump, netd_netlink_message_t *message)
{
    static uint8_t raw[8192]; /* Single netd event-loop owner. */
    size_t received;
    int status = netd_kobox2_wifi_family(raw, sizeof(raw), &received);
    if (status) return status;
    struct route_header source;
    if (received < sizeof(source)) return -EPROTO;
    memcpy(&source, raw, sizeof(source));
    if (source.length != received || received < 20) return -EPROTO;
    if (source.type == 2) {
        int32_t error;
        memcpy(&error, raw + 16, sizeof(error));
        return error < 0 ? error : -EPROTO;
    }
    if (source.type != CTRL_ID || raw[16] != CTRL_NEWFAMILY) return -EPROTO;
    size_t start = message->length;
    if (sizeof(message->data) - start < 20) return -EMSGSIZE;
    memcpy(message->data + start + 16, raw + 16, 4);
    message->length += 20;
    uint16_t id = 0;
    int named = 0;
    for (size_t at = 20; at < received;) {
        uint16_t attr[2];
        if (received - at < sizeof(attr)) return -EPROTO;
        memcpy(attr, raw + at, sizeof(attr));
        size_t padded = (attr[0] + 3u) & ~3u;
        if (attr[0] < 4 || padded > received - at) return -EPROTO;
        unsigned type = attr[1] & 0x3fff;
        if (type == FAMILY_ID) {
            if (attr[0] != 6) return -EPROTO;
            memcpy(&id, raw + at + 4, sizeof(id));
        } else if (type == FAMILY_NAME) {
            named = attr[0] == 4 + sizeof("nl80211") &&
                !memcmp(raw + at + 4, "nl80211", sizeof("nl80211"));
        }
        if ((type >= FAMILY_ID && type <= MAXATTR) || type == MCAST_GROUPS) {
            if (padded > sizeof(message->data) - message->length) return -EMSGSIZE;
            memcpy(message->data + message->length, raw + at, padded);
            message->length += (uint16_t)padded;
        }
        at += padded;
    }
    if (!named || id <= CTRL_ID) return -EPROTO;
    if (filter_id && filter_id != id) return -ENOENT;
    struct route_header reply = {message->length - start, CTRL_ID, dump ? 2 : 0,
        request->sequence, 0};
    memcpy(message->data + start, &reply, sizeof(reply));
    return 0;
}

static int generic_lookup(const struct route_header *header, const uint8_t *packet,
    netd_netlink_message_t *message)
{
    if (header->length < 20) return -EINVAL;
    if (header->type != CTRL_ID) return -ENOENT;
    if (packet[16] != CTRL_GETFAMILY) return -EOPNOTSUPP;
    int dump = (header->flags & 0x300) == 0x300;
    uint16_t filter_id = 0;
    const char *name = NULL;
    for (size_t at = 20; at < header->length;) {
        uint16_t attr[2];
        size_t remaining = header->length - at;
        if (remaining < sizeof(attr)) return -EINVAL;
        memcpy(attr, packet + at, sizeof(attr));
        if (attr[0] < 4 || attr[0] > remaining) return -EINVAL;
        size_t size = attr[0] - 4;
        const uint8_t *value = packet + at + 4;
        if (attr[1] == FAMILY_ID) {
            if (size != sizeof(filter_id)) return -EINVAL;
            memcpy(&filter_id, value, sizeof(filter_id));
        } else if (attr[1] == FAMILY_NAME) {
            if (!size || value[size - 1] || memchr(value, 0, size - 1)) return -EINVAL;
            name = (const char *)value;
        }
        at += (attr[0] + 3u) & ~3u;
    }
    memset(message, 0, sizeof(*message));
    if (!dump) {
        if (!filter_id && !name) return -EINVAL;
        if (name && strcmp(name, "nlctrl") && strcmp(name, "nl80211")) return -ENOENT;
        if ((name && !strcmp(name, "nl80211")) || (filter_id && filter_id != CTRL_ID)) {
            if (name && !strcmp(name, "nlctrl")) return -ENOENT;
            return wireless_family(header, filter_id, 0, message);
        }
    }
    const uint16_t id = CTRL_ID;
    const uint8_t generic[4] = {CTRL_NEWFAMILY, 2};
    const uint32_t version = 2, zero = 0;
    route_record(message, CTRL_ID, header, 0, generic, sizeof(generic));
    route_attribute(message, FAMILY_NAME, "nlctrl", sizeof("nlctrl"));
    route_attribute(message, FAMILY_ID, &id, sizeof(id));
    route_attribute(message, VERSION, &version, sizeof(version));
    route_attribute(message, HDRSIZE, &zero, sizeof(zero));
    route_attribute(message, MAXATTR, &zero, sizeof(zero));
    struct route_header reply = {message->length, CTRL_ID, dump ? 2 : 0, header->sequence, 0};
    memcpy(message->data, &reply, sizeof(reply));
    if (dump) {
        int status = wireless_family(header, 0, 1, message);
        if (status && status != -ENOENT) return status;
        if (sizeof(message->data) - message->length < 20) return -EMSGSIZE;
        struct route_header done = {20, 3, 2, header->sequence, 0};
        memcpy(message->data + message->length, &done, sizeof(done));
        memset(message->data + message->length + 16, 0, 4);
        message->length += 20;
    }
    return 0;
}

/* Preserve Linux datagram boundaries for PEEK/TRUNC and publish only a
 * complete dump. Netd serializes NIC RPCs on its event loop. */
static int radio_query(netd_netlink_socket_state_t *socket, const struct route_header *header,
    const uint8_t *packet, netd_netlink_message_t *scratch)
{
    enum { GET_WIPHY = 1, GET_INTERFACE = 5, WIPHY = 1, IFINDEX = 3, IFNAME = 4,
        SPLIT_WIPHY_DUMP = 174 };
    int interface = packet[16] == GET_INTERFACE;
    uint32_t phy = 0;
    int filter_phy = 0, filter_index = 0;
    if (header->length < 20 || !(header->flags & 1) ||
        (!interface && (packet[16] != GET_WIPHY || (header->flags & 0x300) != 0x300)) ||
        (interface && (header->flags & 0x300))) return -EOPNOTSUPP;
    for (size_t offset = 20; offset < header->length;) {
        uint16_t attr[2];
        if (header->length - offset < 4) return -EINVAL;
        memcpy(attr, packet + offset, 4);
        if (attr[0] < 4 || attr[0] > header->length - offset) return -EINVAL;
        if (attr[1] == IFINDEX) {
            uint32_t index;
            if (attr[0] != 8) return -EINVAL;
            memcpy(&index, packet + offset + 4, 4);
            if (index != 1) return -ENODEV;
            filter_index = 1;
        } else if (interface && attr[1] == WIPHY && attr[0] == 8) {
            memcpy(&phy, packet + offset + 4, 4);
            filter_phy = 1;
        } else if (interface || attr[1] != SPLIT_WIPHY_DUMP || attr[0] != 4) {
            return -EOPNOTSUPP;
        }
        offset += (attr[0] + 3u) & ~3u;
    }
    if (interface && !filter_index) return -EINVAL;
    if (socket->queue_len == NETD_NETLINK_QUEUE_CAPACITY) return -EAGAIN;
    memset(scratch, 0, sizeof(*scratch));
    int status = wireless_family(header, header->type, 0, scratch);
    if (status) return status;
    if (!socket->bound) {
        netd_netlink_bind_t binding = {.handle = socket->handle, .groups = socket->groups};
        status = netd_netlink_socket_bind(&binding);
        if (status) return status;
    }
    struct wireless_datagram *head = NULL, **tail = &head;
    static uint8_t raw[8192];
    size_t length, total = 0;
    int done = 0;
    enum netd_wiphy_operation operation = interface ? NETD_INTERFACE_START : NETD_WIPHY_START;
    do {
        status = netd_kobox2_wifi_wiphy(operation,
            raw, sizeof(raw), &length);
        operation = NETD_WIPHY_NEXT;
        if (status) break;
        if (!length || length > sizeof(raw)) { status = -EPROTO; break; }
        total += length;
        if (total > 128 * 1024) { status = -EMSGSIZE; break; }
        for (size_t at = 0; at < length;) {
            struct route_header reply;
            if (length - at < sizeof(reply)) { status = -EPROTO; break; }
            memcpy(&reply, raw + at, sizeof(reply));
            if (done || reply.length < sizeof(reply) || reply.length > length - at ||
                reply.sequence != 1 || (reply.type != header->type && reply.type != 2 &&
                    reply.type != 3)) { status = -EPROTO; break; }
            if (interface && reply.type == header->type) {
                if (reply.length < 20) { status = -EPROTO; break; }
                for (size_t off = at + 20; off < at + reply.length;) {
                    uint16_t attr[2];
                    if (at + reply.length - off < 4) { status = -EPROTO; break; }
                    memcpy(attr, raw + off, 4);
                    if (attr[0] < 4 || attr[0] > at + reply.length - off) { status = -EPROTO; break; }
                    size_t padded = (attr[0] + 3u) & ~3u;
                    if (attr[1] == IFINDEX && attr[0] == 8) {
                        uint32_t primary = 1;
                        memcpy(raw + off + 4, &primary, 4);
                    } else if (attr[1] == IFNAME) {
                        /* The hosted interface is wlan0; both names occupy an
                         * eight-byte aligned payload. Never overwrite the next attribute. */
                        if (padded != 12) { status = -EPROTO; break; }
                        attr[0] = 4 + sizeof("net0");
                        memcpy(raw + off, attr, 4);
                        memset(raw + off + 4, 0, 8);
                        memcpy(raw + off + 4, "net0", sizeof("net0"));
                    } else if (attr[1] == WIPHY && filter_phy &&
                        (attr[0] != 8 || memcmp(raw + off + 4, &phy, 4))) {
                        status = -ENODEV;
                        break;
                    }
                    off += padded;
                }
                if (status) break;
            }
            done = reply.type == 2 || reply.type == 3 ||
                (interface && !(header->flags & 4));
            reply.sequence = header->sequence;
            reply.pid = socket->pid;
            memcpy(raw + at, &reply, sizeof(reply));
            at += (reply.length + 3u) & ~3u;
        }
        if (status) break;
        struct wireless_datagram *part = malloc(sizeof(*part) + length);
        if (!part) { status = -ENOMEM; break; }
        part->next = NULL;
        part->length = length;
        memcpy(part->bytes, raw, length);
        *tail = part;
        tail = &part->next;
    } while (!done);
    int closed = netd_kobox2_wifi_wiphy(NETD_WIPHY_CLOSE, raw, 1, &length);
    if (status || closed) {
        free_datagrams(head);
        return status ? status : closed;
    }
    unsigned slot = (socket->queue_head + socket->queue_len) % NETD_NETLINK_QUEUE_CAPACITY;
    socket->wireless[slot] = head;
    ++socket->queue_len;
    (void)notify(socket, NETD_POLLIN);
    return 0;
}

static void route_link_record(netd_netlink_message_t *message, const struct route_header *header,
    const struct netd_interface_snapshot *snapshot)
{
    uint32_t flags = 2 | 0x1000; /* broadcast, multicast */
    if (snapshot->admin_up) flags |= 1;
    if (snapshot->carrier) flags |= 0x40 | 0x10000;
    struct route_link link = {0, 0, 1, 1, flags, 0};
    route_record(message, 16, header, 0, &link, sizeof(link));
    route_attribute(message, 3, "net0", 5);
    route_attribute(message, 1, snapshot->mac, 6);
    const uint8_t broadcast[6] = {255,255,255,255,255,255};
    route_attribute(message, 2, broadcast, 6);
    route_attribute(message, 4, &snapshot->mtu, 4);
    route_attribute(message, 33, &snapshot->carrier, 1);
    uint8_t state = snapshot->admin_up ? (snapshot->carrier ? 6 : 2) : 2;
    route_attribute(message, 16, &state, 1);
}

static int ipv4_records(netd_netlink_message_t *message, const struct route_header *header,
    const struct netd_interface_snapshot *snapshot, int routes)
{
    uint8_t prefix = 0;
    int zero = 0;
    for (unsigned i = 0; i < 32; ++i) {
        int bit = snapshot->netmask[i / 8] & (0x80u >> (i % 8));
        if (!bit) zero = 1;
        else if (zero) return -22;
        else ++prefix;
    }
    if (routes) {
        ipv4_route(message, header, snapshot, prefix, 0);
        if (memcmp(snapshot->gateway, (uint8_t[4]){0}, 4))
            ipv4_route(message, header, snapshot, prefix, 1);
    } else {
        struct route_address address = {2, prefix, 0x80, 0, 1};
        route_record(message, 20, header, 0, &address, sizeof(address));
        route_attribute(message, 1, snapshot->address, 4);
        route_attribute(message, 2, snapshot->address, 4);
        route_attribute(message, 4, snapshot->broadcast, 4);
        route_attribute(message, 3, "net0", 5);
    }
    if (!routes) {
        uint32_t length = message->length;
        memcpy(message->data, &length, sizeof(length));
    }
    return 0;
}

static void multicast_ipv4(const struct netd_interface_snapshot *snapshot, int removed)
{
    for (int routes = 0; routes <= 1; ++routes) {
        netd_netlink_message_t message = {0};
        if (ipv4_records(&message, &(struct route_header){0}, snapshot, routes)) return;
        message.group = routes ? 0x40 : 0x10; /* RTMGRP_IPV4_ROUTE or RTMGRP_IPV4_IFADDR */
        for (size_t at = 0; at < message.length;) {
            struct route_header header;
            memcpy(&header, message.data + at, sizeof(header));
            if (removed) ++header.type; /* RTM_DELADDR or RTM_DELROUTE */
            header.flags = 0;
            memcpy(message.data + at, &header, sizeof(header));
            at += (header.length + 3u) & ~3u;
        }
        for (unsigned i = 0; i < NETD_NETLINK_MAX; ++i) {
            netd_netlink_socket_state_t *socket = &sockets[i];
            if (!socket->bound || socket->protocol || !(socket->groups & message.group)) continue;
            if (socket->queue_len == NETD_NETLINK_QUEUE_CAPACITY) {
                socket->overrun = 1;
            } else {
                unsigned tail = (socket->queue_head + socket->queue_len) % NETD_NETLINK_QUEUE_CAPACITY;
                socket->queue[tail] = message;
                ++socket->queue_len;
            }
            (void)notify(socket, NETD_POLLIN);
        }
    }
}

void netd_netlink_ipv4_changed(void)
{
    static struct netd_interface_snapshot previous;
    struct netd_interface_snapshot current = {0};
    if (netd_libuinet_interface_snapshot(&current) < 0) return;
    if (previous.has_address == current.has_address &&
        !memcmp(previous.address, current.address, 4) &&
        !memcmp(previous.netmask, current.netmask, 4) &&
        !memcmp(previous.broadcast, current.broadcast, 4) &&
        !memcmp(previous.gateway, current.gateway, 4)) return;
    if (previous.has_address) multicast_ipv4(&previous, 1);
    if (current.has_address) multicast_ipv4(&current, 0);
    previous = current;
}

static int netlink_ack(const struct route_header *header, const uint8_t *packet,
    netd_netlink_message_t *message, int error)
{
    memset(message, 0, sizeof(*message));
    /* NLMSG_ERROR echoes the request payload on failure and the header on ACK. */
    size_t echo = error ? header->length : sizeof(*header);
    size_t length = sizeof(*header) + sizeof(int32_t) + echo;
    if (length > sizeof(message->data) - message->length) return -EMSGSIZE;
    uint8_t *out = message->data + message->length;
    struct route_header ack = {(uint32_t)length, 2, error ? 0 : 0x100,
        header->sequence, 0};
    memcpy(out, &ack, sizeof(ack));
    memcpy(out + sizeof(ack), &error, sizeof(int32_t));
    memcpy(out + sizeof(ack) + sizeof(int32_t), packet, echo);
    message->length += (uint16_t)length;
    return 0;
}

static int generic_reply(const struct route_header *header, const uint8_t *packet,
    netd_netlink_message_t *message, unsigned *count)
{
    *count = 1;
    if (!(header->flags & 1)) return -EINVAL;
    int error = generic_lookup(header, packet, message);
    if (!error && (!(header->flags & 4) || (header->flags & 0x300) == 0x300)) return 0;
    /* Linux queues the unicast reply and ACK separately. A reader that stops
     * at the reply can subsequently receive the ACK in its own recvmsg. */
    if (!error) { ++message; ++*count; }
    return netlink_ack(header, packet, message, error);
}

int netd_netlink_socket_send(const netd_io_t *request, size_t *out_sent)
{
    if (!request || !out_sent) return -22;
    *out_sent = 0;
    netd_netlink_socket_state_t *socket = find_socket(request->handle);
    if (!socket) return -9;
    if (socket->protocol == NETD_NETLINK_KOBJECT_UEVENT) return -95;
    if (!request->length || request->length > NETD_IO_BYTES) return -22;
    if (request->addr.addr_be || request->addr.port_be) return -95;

    /* Stage everything before binding or publishing: malformed multi-record
     * sends and queue exhaustion must never expose partial dumps. */
    netd_netlink_message_t pending[2];
    unsigned count = 0;
    struct netd_interface_snapshot snapshot = {0};
    int present = socket->protocol == 0 ? netd_libuinet_interface_snapshot(&snapshot) : 0;
    if (present < 0) return present;
    for (size_t offset = 0; offset < request->length;) {
        struct route_header header;
        size_t remaining = request->length - offset;
        if (remaining < sizeof(header)) return -22;
        memcpy(&header, request->data + offset, sizeof(header));
        if (header.length < 17 || header.length > remaining) return -22;
        size_t aligned = ((size_t)header.length + 3u) & ~3u;
        if (aligned > remaining && header.length != remaining) return -22;
        if (socket->protocol == NETD_NETLINK_GENERIC) {
            if (aligned < remaining) return -EOPNOTSUPP;
            if (header.type > CTRL_ID && header.length >= 20 &&
                (request->data[offset + 16] == 5 ||
                    (request->data[offset + 16] == 1 && (header.flags & 0x300) == 0x300))) {
                int status = radio_query(socket, &header, request->data + offset, pending);
                if (!status) *out_sent = request->length;
                return status;
            }
            int status = generic_reply(&header, request->data + offset, pending, &count);
            if (status) return status;
            break;
        }
        if ((header.type == 18 || header.type == 16 || header.type == 19) &&
            (header.flags & 1) && !(header.flags & ~5u) && !count && aligned >= remaining) {
            struct route_link link;
            if (header.length < sizeof(header) + sizeof(link)) return -EINVAL;
            const uint8_t *packet = request->data + offset;
            memcpy(&link, packet + sizeof(header), sizeof(link));
            size_t fixed = sizeof(header) + sizeof(link);
            int error = 0;
            if (header.type == 18) {
                int by_name = header.length == fixed + 12;
                if (by_name) {
                    uint16_t attr[2];
                    memcpy(attr, packet + fixed, sizeof(attr));
                    if (attr[1] != 3 || attr[0] < 5 || attr[0] > 12) return -EINVAL;
                    if (attr[0] != 9 || memcmp(packet + fixed + 4, "net0", 5)) error = -ENODEV;
                } else if (header.length != fixed) return -EOPNOTSUPP;
                if (!present || (link.index != 1 && !(by_name && !link.index))) error = -ENODEV;
                if (!error) {
                    route_link_record(&pending[count], &header, &snapshot);
                    struct route_header reply = {pending[count].length, 16, 0, header.sequence, 0};
                    memcpy(pending[count++].data, &reply, sizeof(reply));
                }
            } else {
                /* dev_open already raised the NIC during attachment. Only acknowledge
                 * the exact IFF_UP state the live interface currently reports. */
                if (!present || link.index != 1) error = -ENODEV;
                else if (header.length != fixed || link.change != 1 || link.flags & ~1u ||
                    !!(link.flags & 1) != !!snapshot.admin_up) error = -EOPNOTSUPP;
            }
            if (error || (header.flags & 4)) {
                int status = netlink_ack(&header, packet, &pending[count++], error);
                if (status) return status;
            }
            break;
        }
        if (header.type != 18 && header.type != 22 && header.type != 26) return -95;
        if ((header.flags & 0x301) != 0x301 ||
            (header.flags & ~0x305u)) return -95;
        uint8_t family = request->data[offset + 16];
        /* glibc sends a one-byte rtgenmsg for both dumps. Accept the
         * corresponding complete fixed header too, validating attributes. */
        size_t fixed = header.type == 18 ? 16 : header.type == 22 ? 8 : 12;
        size_t payload = header.length - 16;
        /* BusyBox includes C struct tail padding in nlmsg_len. Only the
         * rtgen_family byte is defined for these short dump requests. */
        if (payload > 4) {
            if (payload < fixed) return -22;
            size_t at = 16 + fixed;
            while (at < header.length) {
                uint16_t length;
                if (header.length - at < 4) return -22;
                memcpy(&length, request->data + offset + at, 2);
                if (length < 4 || length > header.length - at) return -22;
                at += (length + 3u) & ~3u;
                if (at > header.length) return -22;
            }
        }
        int emit = present && (family == 0 || family == (header.type == 18 ? 17 : 2));
        if (header.type != 18 && !snapshot.has_address) emit = 0;
        /* This read-only glibc path accepts one dump per SEND. Batches
         * would require more queue credit than POLLOUT promises. */
        if (count != 0) return -95;
        netd_netlink_message_t *message = &pending[count++];
        memset(message, 0, sizeof(*message));
        if (emit) {
            if (header.type == 18) {
                route_link_record(message, &header, &snapshot);
            } else {
                int error = ipv4_records(message, &header, &snapshot, header.type == 26);
                if (error) return error;
            }
            uint32_t length = message->length;
            if (header.type != 26) memcpy(message->data, &length, 4);
        }
        /* One dump occupies one queue slot, matching POLLOUT admission. */
        struct route_header done = {20, 3, 2, header.sequence, 0};
        memcpy(message->data + message->length, &done, sizeof(done));
        message->length += 20; /* zeroed int32 success follows the header */
        offset += aligned > remaining ? remaining : aligned;
    }
    if (count > NETD_NETLINK_QUEUE_CAPACITY - socket->queue_len) return -11;
    if (!socket->bound) {
        netd_netlink_bind_t binding = {.handle = socket->handle, .groups = socket->groups};
        int status = netd_netlink_socket_bind(&binding);
        if (status) return status;
    }
    for (unsigned i = 0; i < count; ++i) {
        for (size_t at = 0; at < pending[i].length;) {
            uint32_t length;
            memcpy(&length, pending[i].data + at, 4);
            memcpy(pending[i].data + at + 12, &socket->pid, 4);
            at += (length + 3u) & ~3u;
        }
        unsigned tail = (socket->queue_head + socket->queue_len) % NETD_NETLINK_QUEUE_CAPACITY;
        socket->queue[tail] = pending[i];
        ++socket->queue_len;
    }
    (void)notify(socket, NETD_POLLIN);
    *out_sent = request->length;
    return 0;
}

int netd_netlink_socket_readiness(uint64_t handle, pacha_fd_t *out)
{
    netd_netlink_socket_state_t *socket = find_socket(handle);
    if (!socket || !out) return -9;
    if (!socket->readiness) {
        const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
            PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_TRANSFER;
        pacha_fd_t fd = pacha_vmo_create(PACHA_READINESS_BYTES, rights, 0);
        if (fd < 16) return -12;
        struct pacha_readiness *page = pacha_mmap(fd, PACHA_READINESS_BYTES,
            PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
        if (!page) { (void)pacha_fd_close(fd); return -12; }
        page->identity = handle;
        socket->readiness_fd = fd;
        socket->readiness = page;
        (void)notify(socket, 0);
    }
    *out = socket->readiness_fd;
    return 0;
}

int netd_netlink_socket_arm(uint64_t handle, pacha_fd_t fd, int prefer_retained, uint64_t *retained)
{
    netd_netlink_socket_state_t *socket=find_socket(handle);
    if (!socket) return -9;
    struct pacha_fd_info info;
    const uint64_t required=PACHA_FD_RIGHT_SEND | PACHA_FD_RIGHT_WAIT |
        PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE;
    if (fd < 16 || pacha_fd_get_info(fd,&info) || info.kind!=PACHA_FD_KIND_CHANNEL ||
        (info.rights&required)!=required) return -9;
    /* Each blocking invocation owns a distinct doorbell. A sibling reader
     * cannot consume its wake between registration and the local recheck. */
    /* One reusable subscription per socket. All concurrent waiters keep
     * independent channels and the existing transient subscription quota. */
    unsigned transient = 0;
    int reusable = prefer_retained;
    for (unsigned i = 0; i < NETD_NETLINK_MAX; ++i) {
        for (struct netd_netlink_watch *w = sockets[i].watches; w; w = w->next) {
            if (!w->retained) ++transient;
            else if (&sockets[i] == socket) reusable = 0;
        }
    }
    if (!reusable && transient >= 256) return -24;
    struct netd_netlink_watch *watch=calloc(1,sizeof(*watch));
    if(!watch)return -12;
    *watch=(struct netd_netlink_watch){.next=socket->watches,.fd=fd,.retained=reusable};
    *retained = reusable;
    socket->watches=watch;
    return 0;
}
