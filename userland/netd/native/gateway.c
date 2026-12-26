#include "driver.h"
#include "lan.h"
#include <endian.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 同じ出口に経路を置く LAN 同士でアドレスと公開ポートを重複させない。 */
static bool overlaps(const struct kobox_gateway *g, uint32_t address, uint32_t mask)
{
    return !((g->network ^ address) & g->mask & mask);
}

static bool private_network(const struct kobox_gateway *g)
{
    uint32_t first = be32toh(g->network);
    uint32_t last = first | ~be32toh(g->mask);

    return (first >= 0x0a000000 && last <= 0x0affffff) ||
           (first >= 0xac100000 && last <= 0xac1fffff) ||
           (first >= 0xc0a80000 && last <= 0xc0a8ffff);
}

static bool port_in_use(const struct kobox_gateway *g, const struct kobox_ip_rule *rule)
{
    for (unsigned i = 0; i < g->count; ++i) {
        const struct kobox_ip_rule *other = &g->rules[i];
        if (other->kind == KN_PUBLISH && other->protocol == rule->protocol &&
            other->port == rule->port) {
            return true;
        }
    }
    return false;
}

static int add_rule(struct kobox_gateway *g, const struct kobox_ip_rule *rule)
{
    if (g->count >= KN_MAX_RULES) {
        return -E2BIG;
    }
    if (rule->protocol != IPPROTO_TCP && rule->protocol != IPPROTO_UDP &&
        (rule->protocol || rule->port)) {
        return -EINVAL;
    }

    if (rule->kind == KN_PUBLISH) {
        uint32_t host = be32toh(rule->address & ~g->mask);
        if (!rule->protocol || be16toh(rule->port) < 1024 || !rule->target ||
            (rule->address & g->mask) != g->network ||
            host < 2 || host == ~be32toh(g->mask)) {
            return -EINVAL;
        }
        if (port_in_use(g, rule)) {
            return -EADDRINUSE;
        }
    } else {
        uint32_t hosts = ~be32toh(rule->mask);
        if ((rule->kind != KN_ALLOW && rule->kind != KN_DENY) ||
            (hosts & (hosts + 1)) || (rule->address & ~rule->mask) || rule->target) {
            return -EINVAL;
        }
    }
    g->rules[g->count++] = *rule;
    return 0;
}

static int check_conflicts(const struct resource *lan)
{
    const struct kobox_gateway *g = lan->gateway;
    for (struct resource *r = resources; r; r = r->next) {
        const struct kobox_gateway *other = r->gateway;
        if (!other || other == g || !r->active || r->via != lan->via) {
            continue;
        }
        if (overlaps(g, other->network, other->mask)) {
            return -EADDRINUSE;
        }
        for (unsigned i = 0; i < g->count; ++i) {
            const struct kobox_ip_rule *rule = &g->rules[i];
            if (rule->kind == KN_PUBLISH && port_in_use(other, rule)) {
                return -EADDRINUSE;
            }
        }
    }
    return 0;
}

static int submit(const struct resource *lan, int operation)
{
    const struct kobox_gateway *g = lan->gateway;
    size_t bytes = sizeof *g + g->count * sizeof *g->rules;

    memset(backend, 0, sizeof *backend);
    backend->space = lan->space;
    backend->index = lan->via->space;
    backend->message.operation = operation;
    backend->message.length = bytes;
    memcpy(backend->message.data, g, bytes);
    return driver_request();
}

static void close_link(struct resource *lan)
{
    struct kobox_gateway *g = lan->gateway;
    if (g->inside > 0) {
        int error = submit(lan, KN_GATEWAY_CLOSE);
        if (error) {
            fprintf(stderr, "netd: gateway teardown failed (%d)\n", error);
        }
        g->inside = 0;
    }
}

void gateway_stop(struct resource *lan)
{
    if (lan->gateway) {
        close_link(lan);
        free(lan->gateway);
        lan->gateway = NULL;
    }
}

/* LAN の作成時に選んだ DNS と、リースで変わる実際の宛先を区別する。
 * 0 は出口に追従、全ビット 1 はリゾルバを配布しない指定。 */
static int update_link(struct resource *lan)
{
    struct kobox_gateway *g = lan->gateway;
    struct uplink_state state;
    int outside = uplink_state(lan->via, &state);
    if (outside < 0) {
        return outside;
    }
    if (overlaps(g, state.address, state.mask)) {
        return -EADDRINUSE;
    }
    uint32_t dns = lan->resolver;
    if (!dns) {
        dns = state.dns;
    } else if (dns == UINT32_MAX) {
        dns = 0;
    }
    if (dns && (be32toh(dns) >= 0xe0000000 || (be32toh(dns) >> 24) == 127 ||
                (dns & g->mask) == g->network)) {
        return -EINVAL;
    }
    /* TUN/TAP の利用プロセスは LAN より後に起動してもよい。 */
    if (!outside) {
        return 0;
    }
    if (g->inside && g->outside != outside) {
        close_link(lan);
    }
    if (g->inside && g->external == state.address && g->dns == dns) {
        return 0;
    }

    g->external = state.address;
    g->outside = outside;
    g->dns = dns;
    if (g->inside) {
        return submit(lan, KN_GATEWAY_REFRESH);
    }
    int index = submit(lan, KN_GATEWAY_OPEN);
    if (index <= 0) {
        return index ? index : -EPROTO;
    }
    g->inside = index;
    return 0;
}

int gateway_configure(struct resource *lan, const struct net_request *request)
{
    struct kobox_gateway *g = lan->gateway;
    if (!g || lan->active) {
        return -EPERM;
    }
    if (request->method == NET_ADD_RULE) {
        return add_rule(g, &request->rule);
    }
    if (request->method != NET_ENABLE || !private_network(g)) {
        return -EINVAL;
    }
    int error = check_conflicts(lan);
    if (!error) {
        error = update_link(lan);
    }
    if (!error) {
        lan->active = true;
    }
    return error;
}

void gateway_refresh(const struct resource *via)
{
    for (struct resource *lan = resources; lan; lan = lan->next) {
        if (lan->gateway && lan->active && lan->via == via && update_link(lan)) {
            close_link(lan);
        }
    }
}

void gateway_offline(struct resource *via)
{
    for (struct resource *lan = resources; lan; lan = lan->next) {
        if (lan->gateway && lan->via == via) {
            close_link(lan);
        }
    }
}

int gateway_online(struct resource *via)
{
    for (struct resource *lan = resources; lan; lan = lan->next) {
        if (lan->gateway && lan->active && lan->via == via) {
            int error = update_link(lan);
            if (error) {
                gateway_offline(via);
                return error;
            }
        }
    }
    return 0;
}

static const struct resource *lookup(int id)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->role == LAN && r->space == id && r->active) {
            return r;
        }
    }
    return NULL;
}

uint32_t gateway_dns(int space)
{
    for (struct resource *r = resources; r; r = r->next) {
        if (r->role == RESERVATION && r->space == space && r->index > 0) {
            const struct resource *lan = lookup(r->lan);
            const struct kobox_gateway *g = lan ? lan->gateway : NULL;
            if (g && g->inside) {
                return g->dns;
            }
        }
    }
    return 0;
}

bool gateway_reserved(const struct kobox_gateway *g, uint32_t address)
{
    for (unsigned i = 0; i < g->count; ++i) {
        if (g->rules[i].kind == KN_PUBLISH && g->rules[i].address == address) {
            return true;
        }
    }
    return false;
}

void gateway_forget(const struct resource *port)
{
    const struct resource *lan = lookup(port->lan);
    const struct kobox_gateway *g = lan ? lan->gateway : NULL;
    if (g && g->inside) {
        memset(backend, 0, sizeof *backend);
        backend->space = port->lan;
        backend->index = lan->via->space;
        backend->address = port->config.address;
        backend->message.operation = KN_FORGET;
        driver_request();
    }
}
