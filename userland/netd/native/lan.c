#include "driver.h"
#include "lan.h"
#include <endian.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* LAN と参加者は別の名前空間に置く。予約を閉じると対応する veth だけが消える。 */
static void disconnect(struct resource *port)
{
    if (port->index > 0) {
        driver_command(KN_UNLINK, port->index, port->space);
        gateway_forget(port);
    }
    port->index = 0;
    port->space = 0;
    port->lan = 0;
}

static void revoke(struct resource *owner)
{
    gateway_stop(owner);
    for (struct resource *r = resources; r; r = r->next) {
        if (r->role != RESERVATION || !r->lan) {
            continue;
        }
        int id = owner->role == LAN ? r->lan : r->space;
        if (id == owner->space) {
            disconnect(r);
        }
    }
}

void network_release(struct resource *endpoint)
{
    if (endpoint->role == UPLINK) {
        uplink_release(endpoint);
        return;
    }
    if (endpoint->role == TUN_NOTICE || endpoint->role == SOCKET_NOTICE) {
        return;
    }
    if (endpoint->role == RESERVATION) {
        disconnect(endpoint);
        return;
    }

    if (endpoint->role == LAN || endpoint->role == MANAGER) {
        revoke(endpoint);
    }
    /* 管理端を閉じても、使用中のソケットから見える lo は維持する。 */
    for (struct resource *r = resources; r; r = r->next) {
        if ((r->role == ACCESS || r->role == MANAGER) && r->space == endpoint->space) {
            return;
        }
    }
    if (endpoint->space) {
        driver_command(KN_RELEASE, 0, endpoint->space);
    }
}

static int create_space(struct resource *via, const struct net_request *request,
                        struct net_reply *reply, int *client)
{
    bool external = via != NULL;
    bool bridge = request->method == NET_NEW_LAN || external;
    struct resource owner = {
        .role = bridge ? LAN : MANAGER,
        .active = bridge && !external,
        .via = via,
        .socket = -1,
        .config = request->link,
    };
    if (bridge) {
        uint32_t base = be32toh(owner.config.address);
        uint32_t hosts = ~be32toh(owner.config.mask);
        if (hosts < 3 || hosts > 0x00ffffffu || (hosts & (hosts + 1)) ||
            (base & hosts) || !base || (base >> 24) == 127 || base >= 0xe0000000u) {
            return -EINVAL;
        }
    }

    owner.space = driver_command(KN_NAMESPACE, 0, 0);
    if (owner.space < 0) {
        return owner.space;
    }
    int error = bridge ? driver_command(KN_BRIDGE, 0, owner.space) : 0;
    if (!error && external) {
        size_t bytes = sizeof *owner.gateway + KN_MAX_RULES * sizeof(struct kobox_ip_rule);
        owner.gateway = calloc(1, bytes);
        if (!owner.gateway) {
            driver_command(KN_RELEASE, 0, owner.space);
            return -ENOMEM;
        }
        owner.gateway->network = owner.config.address;
        owner.gateway->mask = owner.config.mask;
        owner.resolver = request->resolver;
    }
    if (!error) {
        *client = publish_endpoint(owner, reply);
        if (*client >= 0) {
            return 0;
        }
        free(owner.gateway);
        error = *client;
    }
    driver_command(KN_RELEASE, 0, owner.space);
    return error;
}

static bool in_use(int lan, uint32_t address)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->lan == lan && r->config.address == address) {
            return true;
        }
    }
    return false;
}

/* ネットワーク番号とブロードキャストを除いて、LAN 内だけで重複を調べる。 */
static int assign_address(const struct resource *lan, struct kobox_lan_port *config)
{
    uint32_t base = be32toh(lan->config.address);
    uint32_t end = base | ~be32toh(lan->config.mask);
    uint32_t gateway = be32toh(config->router);
    if (lan->gateway) {
        if (gateway && gateway != base + 1) {
            return -EINVAL;
        }
        gateway = base + 1;
    }
    if (gateway && (gateway <= base || gateway >= end)) {
        return -ENETUNREACH;
    }
    if (config->mask && config->mask != lan->config.mask) {
        return -EINVAL;
    }
    config->mask = lan->config.mask;
    if (config->address) {
        uint32_t host = be32toh(config->address);
        if (host <= base || host >= end || host == gateway) {
            return -EADDRNOTAVAIL;
        }
        return in_use(lan->space, config->address) ? -EADDRINUSE : 0;
    }
    for (uint32_t host = base + 1; host < end; ++host) {
        if (lan->gateway && gateway_reserved(lan->gateway, htobe32(host))) {
            continue;
        }
        if (host != gateway && !in_use(lan->space, htobe32(host))) {
            config->address = htobe32(host);
            return 0;
        }
    }
    return -ENOSPC;
}

static int reserve(const struct resource *lan, const struct net_request *request,
                   struct net_reply *reply, int *client)
{
    struct resource port = {
        .role = RESERVATION,
        .socket = -1,
        .lan = lan->space,
        .config = request->link,
    };
    /* カプセル化で必要になる分を除いた上限。経路に合わせて NIC ごとに下げられる。 */
    bool wireguard = lan->via && lan->via->uplink->kind == KN_WIREGUARD;
    uint32_t limit = wireguard ? 1420 : 1500;
    if (!port.config.mtu) {
        port.config.mtu = limit;
    } else if (port.config.mtu < 1280 || port.config.mtu > limit) {
        return -EINVAL;
    }

    int error = assign_address(lan, &port.config);
    if (error) {
        return error;
    }
    reply->address = port.config.address;
    *client = publish_endpoint(port, reply);
    return *client < 0 ? *client : 0;
}

/* 管理端に渡す一回限りの票を照合する。名前空間番号は呼出側から受け取らない。 */
static int attach(int space, struct net_key key)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->role != RESERVATION || !r->lan || r->space ||
            r->key.high != key.high || r->key.low != key.low) {
            continue;
        }
        memset(backend, 0, sizeof *backend);
        backend->space = space;
        backend->index = r->lan;
        backend->message.operation = KN_LINK;
        memcpy(backend->message.data, &r->config, sizeof r->config);
        int index = driver_request();
        if (index < 0) {
            return index;
        }
        r->space = space;
        r->index = index;
        return 0;
    }
    return -EPERM;
}

static int add_route(const struct resource *port, const struct net_request *request)
{
    if (port->index <= 0) {
        return -ENOLINK;
    }
    uint32_t gateway = request->route.gateway;
    uint32_t mask = port->config.mask;
    uint32_t base = port->config.address & mask;
    if ((gateway & mask) != base || gateway == base || gateway == (base | ~mask) ||
        gateway == port->config.address) {
        return -ENETUNREACH;
    }

    memset(backend, 0, sizeof *backend);
    backend->space = port->space;
    backend->socket = port->index;
    backend->address = request->route.destination;
    backend->mask = request->route.mask;
    backend->router = gateway;
    backend->message.operation = KN_ROUTE;
    return driver_request();
}

static int activate(struct resource *owner, uint32_t resolver,
                    struct net_reply *reply, int *client)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->role != RESERVATION || r->space != owner->space) {
            continue;
        }
        int error = driver_command(KN_LINK_UP, r->index, owner->space);
        if (error) {
            revoke(owner);
            return error;
        }
    }

    struct resource access = {
        .role = ACCESS,
        .socket = -1,
        .space = owner->space,
        .resolver = resolver,
    };
    *client = publish_endpoint(access, reply);
    if (*client < 0) {
        revoke(owner);
        return *client;
    }
    owner->active = true;
    return 0;
}

int network_manage(struct resource *endpoint, const struct net_request *request,
                   struct net_reply *reply, int *client)
{
    switch (endpoint->role) {
    case BOOT: {
        if (request->method == NET_PHYSICAL) {
            return uplink_create(-1, reply, client);
        }
        struct resource grant = {.socket = -1};
        if (request->method == NET_INITIAL_ACCESS) {
            grant.role = ACCESS;
        } else if (request->method == NET_CREATOR) {
            grant.role = CREATOR;
        } else {
            return -EPERM;
        }
        *client = publish_endpoint(grant, reply);
        return *client < 0 ? *client : 0;
    }
    case UPLINK:
        if (!endpoint->uplink) {
            return -ENOLINK;
        }
        if (request->method == NET_NEW_UPLINK) {
            return create_space(endpoint, request, reply, client);
        }
        if (request->method == NET_EXIT_STATUS) {
            struct uplink_state state;
            return uplink_state(endpoint, &state) > 0 ? 0 : -ENOLINK;
        }
        if (request->method == NET_REVOKE) {
            uplink_release(endpoint);
            return 0;
        }
        if (request->method == NET_PROVIDER &&
            (endpoint->uplink->kind == KN_TUN || endpoint->uplink->kind == KN_TAP)) {
            struct resource access = {.role = PROVIDER, .via = endpoint, .socket = -1};
            *client = publish_endpoint(access, reply);
            return *client < 0 ? *client : 0;
        }
        break;
    case CREATOR:
        if (request->method == NET_NEW_LAN || request->method == NET_ISOLATE) {
            return create_space(NULL, request, reply, client);
        }
        break;
    case LAN:
        if (request->method == NET_ADD_RULE || request->method == NET_ENABLE) {
            return gateway_configure(endpoint, request);
        }
        if (request->method == NET_REVOKE) {
            endpoint->active = false;
            revoke(endpoint);
            return 0;
        }
        if (request->method == NET_RESERVE && endpoint->active) {
            return reserve(endpoint, request, reply, client);
        }
        break;
    case MANAGER:
        if (endpoint->active) {
            return -EBUSY;
        }
        if (request->method == NET_ATTACH) {
            return attach(endpoint->space, request->key);
        }
        if (request->method == NET_ACTIVATE) {
            return activate(endpoint, request->resolver, reply, client);
        }
        break;
    case RESERVATION:
        if (request->method == NET_ROUTE) {
            return add_route(endpoint, request);
        }
        if (request->method == NET_LINK_STATUS) {
            return endpoint->index > 0 ? 0 : -ENOLINK;
        }
        if (request->method == NET_DISCONNECT) {
            disconnect(endpoint);
            return 0;
        }
        break;
    default:
        break;
    }
    return -EPERM;
}
