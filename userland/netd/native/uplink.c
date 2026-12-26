#include "driver.h"
#include "lan.h"
#include "../../filed/include/filed/wire.h"
#include <endian.h>
#include <errno.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>

/* 物理回線だけが DHCP に追従する。VPN の DNS が未設定でも物理側から補わない。 */
int uplink_state(const struct resource *via, struct uplink_state *state)
{
    if (!via || !via->uplink) {
        return -ENOLINK;
    }
    const struct kobox_uplink *config = via->uplink;
    if (config->kind == KN_PHYSICAL) {
        state->dns = lease_dns();
        return lease_interface(&state->address, &state->mask);
    }
    state->address = config->address;
    state->mask = config->mask;
    state->dns = config->dns;
    return via->index;
}

void lease_changed(void)
{
    for (struct resource *via = resources; via; via = via->next) {
        if (via->uplink && via->uplink->kind == KN_PHYSICAL) {
            gateway_refresh(via);
        }
    }
}

static bool unicast(uint32_t ip)
{
    uint32_t host = be32toh(ip);
    return host >= 0x01000000 && host < 0xe0000000 && (host >> 24) != 127;
}

static bool valid(const struct kobox_uplink *config)
{
    uint32_t hosts = ~be32toh(config->mask);
    if (!unicast(config->address) || !config->mask || (hosts & (hosts + 1))) {
        return false;
    }
    uint32_t host = be32toh(config->address) & hosts;
    if (hosts > 1 && (!host || host == hosts)) {
        return false;
    }
    if (config->dns && !unicast(config->dns)) {
        return false;
    }
    if (config->gateway && (!unicast(config->gateway) || config->gateway == config->address ||
        ((config->gateway ^ config->address) & config->mask))) {
        return false;
    }
    switch (config->kind) {
    case KN_WIREGUARD:
        return !config->gateway && config->port && unicast(config->endpoint) &&
               memcmp(config->private_key, (uint8_t[32]){0}, 32) &&
               memcmp(config->peer_key, (uint8_t[32]){0}, 32);
    case KN_TAP:
        return config->gateway != 0;
    case KN_TUN:
        return true;
    default:
        return false;
    }
}

static int setup(struct resource *via)
{
    struct kobox_uplink *config = via->uplink;
    if (!valid(config)) {
        return -EINVAL;
    }
    int space = driver_command(KN_NAMESPACE, 0, 0);
    if (space < 0) {
        return space;
    }
    via->space = space;
    if (config->kind != KN_WIREGUARD) {
        return 0;
    }

    memset(backend, 0, sizeof *backend);
    backend->space = space;
    backend->message.operation = KN_WG_CREATE;
    backend->message.length = sizeof *config;
    memcpy(backend->message.data, config, sizeof *config);
    int index = driver_request();
    memset(backend->message.data, 0, sizeof *config);
    if (index <= 0) {
        return index ? index : -EPROTO;
    }
    via->index = index;
    return 0;
}

static void release_space(struct resource *via)
{
    if (via->space) {
        int device = via->uplink->kind == KN_WIREGUARD ? via->index : 0;
        driver_command(KN_RELEASE, device, via->space);
        via->space = 0;
    }
}

int uplink_create(int memory, struct net_reply *reply, int *client)
{
    struct resource via = {.role = UPLINK, .socket = -1};
    via.uplink = calloc(1, sizeof *via.uplink);
    if (!via.uplink) {
        return -ENOMEM;
    }

    int error = 0;
    if (memory >= 0) {
        const void *view = file_readonly_window(memory, 4096);
        if (!view) {
            free(via.uplink);
            return -EFAULT;
        }
        memcpy(via.uplink, view, sizeof *via.uplink);
        file_unmap_window((void *)view, 4096);
        error = setup(&via);
        /* 設定後に鍵を保持するのは Linux の WireGuard デバイスだけ。 */
        kobox_clear_key(via.uplink);
    }

    if (!error) {
        *client = publish_endpoint(via, reply);
        if (*client >= 0) {
            return 0;
        }
        error = *client;
    }
    release_space(&via);
    free(via.uplink);
    return error;
}

void tunnel_close(struct resource *stream)
{
    if (stream->socket < 0) {
        return;
    }
    struct resource *via = stream->via;
    if (via && via->index) {
        gateway_offline(via);
        via->index = 0;
    }
    driver_command(KN_CLOSE, stream->socket, 0);
    stream->socket = -1;
    stream->via = NULL;
}

void uplink_release(struct resource *via)
{
    if (!via->uplink) {
        return;
    }
    gateway_offline(via);
    for (struct resource *r = resources; r; r = r->next) {
        if (r->via != via) {
            continue;
        }
        if (r->role == TUN_NOTICE) {
            tunnel_close(r);
            ipc_notify(r->port, 1);
        } else if (r->role == SOCKET_NOTICE && r->socket >= 0) {
            driver_command(KN_CLOSE, r->socket, r->space);
            r->socket = -1;
            ipc_notify(r->port, 1);
        }
        r->via = NULL;
    }
    release_space(via);
    free(via->uplink);
    via->uplink = NULL;
}

/* 一つの出口を一つの open file description に結び付ける。
 * dup や fork では同じ通知端を共有し、最後の close で転送を止める。 */
static int tunnel_open(struct resource *via, struct net_reply *reply, int *client)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->role == TUN_NOTICE && r->via == via) {
            return -EBUSY;
        }
    }
    int fd = driver_request();
    if (fd < 0) {
        return fd;
    }
    struct resource notice = {.role = TUN_NOTICE, .via = via, .socket = fd};
    *client = publish_endpoint(notice, reply);
    if (*client < 0) {
        driver_command(KN_CLOSE, fd, 0);
        return *client;
    }
    return 0;
}

static int tunnel_attach(struct resource *via)
{
    const struct kobox_uplink *config = via->uplink;
    if (via->index) {
        return -EBUSY;
    }
    backend->address = config->address;
    backend->mask = config->mask;
    backend->router = config->gateway;
    int index = driver_request();
    if (index <= 0) {
        return index ? index : -EPROTO;
    }

    /* ゲートウェイ設定も同じドライバ窓を使うため ioctl の応答を退避する。 */
    unsigned char ifreq[sizeof(struct ifreq)];
    memcpy(ifreq, backend->message.data, sizeof ifreq);
    via->index = index;
    int error = gateway_online(via);
    if (error) {
        via->index = 0;
    }
    memset(&backend->message, 0, sizeof backend->message);
    memcpy(backend->message.data, ifreq, sizeof ifreq);
    backend->message.length = sizeof ifreq;
    return error;
}

int tunnel_request(struct resource *access, struct resource *stream,
                   struct net_reply *reply, int *client)
{
    struct resource *via = access->via;
    if (access->role != PROVIDER || !via) {
        return -EPERM;
    }
    backend->space = via->space;
    if (!stream) {
        return tunnel_open(via, reply, client);
    }
    backend->index = via->uplink->kind;
    backend->socket = stream->socket;
    switch (backend->message.operation) {
    case KN_TUN_ATTACH:
        return tunnel_attach(via);
    case KN_SEND:
    case KN_RECV:
    case KN_POLL:
    case KN_IOCTL:
        return driver_request();
    default:
        return -ENOTSOCK;
    }
}
