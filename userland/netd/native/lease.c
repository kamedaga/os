#include "driver.h"
#include "lan.h"
#include "../src/dhcp.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netpacket/packet.h>
#include <pacha/channel.h>
#include <stdio.h>
#include <string.h>

enum { ETH_IPV4 = 0x0800 };
static struct netd_dhcp_client dhcp;
static int packets = -1;
static int links = -1;
static int carrier;
static int device;
static unsigned installed;

static uint64_t now_ms(void)
{
    uint64_t ns;
    return ph_ipc_now(&ns) ? 0 : ns / 1000000;
}

static void prepare(int operation)
{
    memset(backend, 0, sizeof *backend);
    backend->socket = packets;
    backend->message.operation = operation;
}

static void destination(void)
{
    struct sockaddr_ll address = {
        .sll_family = AF_PACKET,
        .sll_protocol = htons(ETH_IPV4),
        .sll_ifindex = device,
    };
    memcpy(backend->message.address, &address, sizeof address);
    backend->message.address_len = sizeof address;
}

static int send_packet(void *unused, const void *frame, size_t length)
{
    (void)unused;
    if (length > sizeof backend->message.data) {
        return -EMSGSIZE;
    }
    prepare(KN_SEND);
    destination();
    memcpy(backend->message.data, frame, length);
    backend->message.length = length;

    int result = driver_request();
    if (result < 0) {
        return result;
    }
    return (size_t)result == length ? 0 : -EIO;
}

static int apply(void)
{
    prepare(KN_CONFIGURE);
    memcpy(&backend->address, dhcp.lease.address, 4);
    memcpy(&backend->mask, dhcp.lease.netmask, 4);
    memcpy(&backend->router, dhcp.lease.gateway, 4);
    int error = driver_request();
    if (!error) {
        installed = dhcp.acks;
        lease_changed();
        const uint8_t *ip = dhcp.lease.address;
        const uint8_t *dns = dhcp.lease.dns;
        fprintf(stderr, "netd: DHCP address=%u.%u.%u.%u DNS=%u.%u.%u.%u lease=%us\n",
                ip[0], ip[1], ip[2], ip[3], dns[0], dns[1], dns[2], dns[3],
                dhcp.lease.seconds);
    }
    return error;
}

int lease_interface(uint32_t *address, uint32_t *mask)
{
    if (!installed) {
        return -ENETDOWN;
    }
    memcpy(address, dhcp.lease.address, sizeof *address);
    memcpy(mask, dhcp.lease.netmask, sizeof *mask);
    return device;
}

uint32_t lease_dns(void)
{
    uint32_t dns = 0;
    if (installed) {
        memcpy(&dns, dhcp.lease.dns, sizeof dns);
    }
    return dns;
}

uint64_t lease_deadline(void)
{
    if (!carrier) {
        return PACHA_FOREVER;
    }
    uint64_t next = dhcp.next_send_ms;
    if (dhcp.state == NETD_DHCP_BOUND) {
        next = dhcp.renew_ms;
    } else if (dhcp.state == NETD_DHCP_RENEWING && dhcp.rebind_ms < next) {
        next = dhcp.rebind_ms;
    } else if (dhcp.state == NETD_DHCP_REBINDING && dhcp.expire_ms < next) {
        next = dhcp.expire_ms;
    }
    return next * 1000000;
}

int lease_owns(int socket)
{
    return socket == packets || socket == links;
}

static void close_packets(void)
{
    if (packets >= 0) {
        driver_command(KN_CLOSE, packets, 0);
        packets = -1;
    }
}

static int open_packets(void)
{
    prepare(KN_OPEN);
    backend->message.domain = AF_PACKET;
    backend->message.type = SOCK_RAW;
    backend->message.protocol = htons(ETH_IPV4);
    packets = driver_request();
    if (packets < 0) {
        return packets;
    }
    prepare(KN_BIND);
    destination();
    return driver_request();
}

static int receive_packets(void)
{
    /* 別の通信が続いても管理要求に制御を返す。 */
    for (unsigned i = 0; i < 32; ++i) {
        prepare(KN_RECV);
        backend->message.length = 2048;
        int n = driver_request();
        if (n == -EAGAIN) {
            break;
        }
        if (n < 0) {
            return n;
        }
        netd_dhcp_receive(&dhcp, backend->message.data, n, now_ms());
    }

    return 0;
}

/* RTMGRP_LINK はリンク変化の合図として扱う。キューのあふれや
 * 複数回の切替があっても、最後にドライバから現在値を取り直す。 */
static int refresh_link(void)
{
    int changed = !device;
    for (;;) {
        prepare(KN_RECV);
        backend->socket = links;
        backend->message.length = 4096;
        int result = driver_request();
        if (result == -EAGAIN) {
            break;
        }
        if (result < 0 && result != -ENOBUFS) {
            return result;
        }
        changed = 1;
    }
    if (!changed) {
        return 0;
    }

    int error = driver_command(KN_INTERFACE, 0, 0);
    if (error) {
        return error;
    }
    device = backend->index;
    if (carrier == backend->carrier) {
        return 0;
    }
    carrier = backend->carrier;
    if (!carrier) {
        close_packets();
        installed = 0;
        lease_changed();
        return driver_command(KN_CONFIGURE, 0, 0);
    }

    uint32_t xid;
    struct pacha_value size = {sizeof xid};
    if (pacha_sys_system_random(size, &xid, sizeof xid) != sizeof xid) {
        return -EIO;
    }
    netd_dhcp_init(&dhcp, backend->mac, xid, send_packet, NULL, NULL);
    return 0;
}

int lease_update(void)
{
    int error = refresh_link();
    if (error || !carrier) {
        return error;
    }

    /* リース有効中は IP パケットのコピーを受け取らず、更新時刻に開き直す。 */
    if (packets < 0) {
        if (dhcp.state == NETD_DHCP_BOUND && now_ms() < dhcp.renew_ms) {
            return 0;
        }
        error = open_packets();
        if (error) {
            return error;
        }
    }
    error = receive_packets();
    if (error) {
        return error;
    }
    netd_dhcp_poll(&dhcp, now_ms(), carrier);
    if (dhcp.state == NETD_DHCP_BOUND) {
        close_packets();
        return installed == dhcp.acks ? 0 : apply();
    }
    if (installed && dhcp.state == NETD_DHCP_SELECTING) {
        installed = 0;
        lease_changed();
        return driver_command(KN_CONFIGURE, 0, 0);
    }
    return 0;
}

int lease_open(void)
{
    enum { NETLINK_ROUTE = 0, RTMGRP_LINK = 1 };
    struct {
        uint16_t family, pad;
        uint32_t pid, groups;
    } address = {.family = AF_NETLINK, .groups = RTMGRP_LINK};

    prepare(KN_OPEN);
    backend->message.domain = AF_NETLINK;
    backend->message.type = SOCK_RAW;
    backend->message.protocol = NETLINK_ROUTE;
    links = driver_request();
    if (links < 0) {
        return links;
    }

    prepare(KN_BIND);
    backend->socket = links;
    memcpy(backend->message.address, &address, sizeof address);
    backend->message.address_len = sizeof address;
    int error = driver_request();
    return error ? error : lease_update();
}

void lease_close(void)
{
    close_packets();
    if (links >= 0) {
        driver_command(KN_CLOSE, links, 0);
        links = -1;
    }
}
