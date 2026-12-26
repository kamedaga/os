#include "topology.h"
#include "../../netd/include/netd/socket.h"
#include <endian.h>
#include <errno.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

int network_creator = PACHA_NO_FD;

static struct lan **find_lan(struct user_resources *owner, const char *name)
{
    struct lan **slot = &owner->lans;
    while (*slot && strcmp((*slot)->name, name)) {
        slot = &(*slot)->next;
    }
    return slot;
}

int network_request(int fd, struct net_request query, int memory,
                    struct net_reply *result, int *received)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(struct net_reply), received ? 1 : 0, PACHA_FOREVER};
    struct pacha_message message;
    ipc_message(&message, &query, sizeof query);
    if (memory >= 0) {
        ipc_attach(&message, memory, PACHA_R_READ | PACHA_R_TRANSFER);
    }
    int status = ipc_call(fd, &message, limit, &box);
    const struct pacha_message *answer = &box.delivery.message;
    if (status || answer->size != sizeof(struct net_reply)) {
        ipc_release(&box);
        return -ENETDOWN;
    }

    struct net_reply reply;
    memcpy(&reply, answer->data, sizeof reply);
    status = reply.result;
    if (!status && received) {
        if (answer->count != 1 || !(answer->rights[0] & PACHA_R_CALL)) {
            status = -EPROTO;
        } else {
            *received = ipc_detach(&box, 0);
        }
    }
    if (result) {
        *result = reply;
    }
    ipc_release(&box);
    return status;
}

static int request(int fd, struct net_request query, struct net_reply *result, int *received)
{
    return network_request(fd, query, -1, result, received);
}

/* 起動端は最上位にだけ渡される。共有する利用端からは新しい名前空間や
 * Desktop への接続を発行できない。 */
int network_prepare(void)
{
    struct net_request access = {.method = NET_INITIAL_ACCESS};
    int error = request(NETWORK_GRANT, access, NULL, &network_grant);
    if (error) {
        return error;
    }
    struct net_request create = {.method = NET_CREATOR};
    error = request(NETWORK_GRANT, create, NULL, &network_creator);
    return error ? error : uplink_prepare();
}

bool connected(const struct deployment *d, unsigned index)
{
    struct net_request query = {.method = NET_LINK_STATUS};
    return d->links[index] >= 0 && !request(d->links[index], query, NULL, NULL);
}

int describe_links(const struct deployment *d, char *out, size_t capacity)
{
    size_t used = 0;
    for (unsigned i = 0; i < d->plan.interface_count; ++i) {
        const struct cap_interface *link = &d->plan.interfaces[i];
        uint32_t ip = be32toh(link->address);
        int n = snprintf(out + used, capacity - used, "  %s lan=%s %u.%u.%u.%u/%u %s\n",
                         link->name, link->lan, ip >> 24, (ip >> 16) & 255,
                         (ip >> 8) & 255, ip & 255, __builtin_popcount(link->mask),
                         connected(d, i) ? "connected" : "disconnected");
        if (n < 0 || (size_t)n >= capacity - used) {
            return -ENOSPC;
        }
        used += n;
    }
    return 0;
}

/* LAN は残し、同名で再作成された出口とは区別して表示する。 */
void network_revoke_uplink(struct user_resources *owner, const char *name)
{
    for (struct deployment *d = owner->deployments; d; d = d->next) {
        if (!strcmp(d->plan.provide, name)) {
            d->provider_revoked = 1;
        }
    }
    for (struct lan *lan = owner->lans; lan; lan = lan->next) {
        if (!strcmp(lan->uplink, name)) {
            lan->revoked = true;
        }
    }
}

static int list_lans(const struct user_resources *owner, struct cap_plan *plan)
{
    size_t used = 0;
    for (struct lan *lan = owner->lans; lan; lan = lan->next) {
        uint32_t ip = be32toh(lan->address);
        size_t left = sizeof plan->output - used;
        int n = snprintf(plan->output + used, left, "%s %u.%u.%u.%u/%u%s%s%s\n",
                         lan->name, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255,
                         ip & 255, __builtin_popcount(lan->mask),
                         lan->uplink[0] ? " internet uplink=" : "", lan->uplink,
                         lan->revoked ? " revoked" : "");
        if (n < 0 || (size_t)n >= left) {
            return -ENOSPC;
        }
        used += n;
    }
    return 0;
}

/* 規則をすべて渡すまでは予約を受け付けない。途中の失敗は管理端を閉じて戻す。 */
static int enable_gateway(int fd, const struct cap_uplink *config)
{
    for (unsigned i = 0; i < config->count; ++i) {
        struct net_request add = {.method = NET_ADD_RULE, .rule = config->rules[i]};
        int error = request(fd, add, NULL, NULL);
        if (error) {
            return error;
        }
    }
    struct net_request enable = {.method = NET_ENABLE};
    return request(fd, enable, NULL, NULL);
}

static int create_lan(const struct user_resources *owner, const struct cap_plan *plan,
                      struct lan **slot)
{
    if (*slot) {
        return -EEXIST;
    }
    const struct cap_uplink *config = &plan->uplink;
    if (config->count > KN_MAX_RULES) {
        return -E2BIG;
    }
    if (!config->name[0] && (config->count || config->dns)) {
        return -EINVAL;
    }
    if (reserve_files(1)) {
        return -EMFILE;
    }
    struct lan *lan = calloc(1, sizeof *lan);
    if (!lan) {
        return -ENOMEM;
    }
    struct net_request query = {.method = NET_NEW_LAN};
    query.link.address = plan->interfaces[0].address;
    query.link.mask = plan->interfaces[0].mask;
    int creator = network_creator;
    if (config->name[0]) {
        creator = uplink_fd(owner, config->name);
        if (creator < 0) {
            free(lan);
            return creator;
        }
        strcpy(lan->uplink, config->name);
        query.method = NET_NEW_UPLINK;
        query.resolver = config->dns;
    }
    int error = request(creator, query, NULL, &lan->port);
    if (!error && lan->uplink[0]) {
        error = enable_gateway(lan->port, config);
        if (error) {
            pacha_sys_fd_close(lan->port);
        }
    }
    if (error) {
        free(lan);
        return error;
    }

    lan->group = plan->group;
    strcpy(lan->name, plan->name);
    lan->address = query.link.address;
    lan->mask = query.link.mask;
    *slot = lan;
    return 0;
}

int lan_command(struct user_resources *owner, struct cap_plan *plan)
{
    if (network_grant < 0) {
        return -EPERM;
    }
    if (plan->op == CAP_LAN_LIST) {
        return list_lans(owner, plan);
    }
    if (!plan->name[0]) {
        return -EINVAL;
    }
    struct lan **slot = find_lan(owner, plan->name);
    if (plan->op == CAP_LAN_CREATE) {
        return create_lan(owner, plan, slot);
    }
    struct lan *lan = *slot;
    if (!lan) {
        return -ENOENT;
    }

    struct net_request revoke = {.method = NET_REVOKE};
    int error = request(lan->port, revoke, NULL, NULL);
    if (error) {
        return error;
    }
    *slot = lan->next;
    pacha_sys_fd_close(lan->port);
    free(lan);
    return 0;
}

int validate_network(struct user_resources *owner, const struct cap_plan *plan, size_t bytes)
{
    if (plan->resolver && (plan->network != CAP_SANDBOX || !plan->interface_count)) {
        return -EINVAL;
    }
    if (plan->provide[0]) {
        if (plan->network != CAP_SANDBOX || plan->interface_count ||
            plan->op == CAP_EXEC || local_info() || network_grant < 0) {
            return -EPERM;
        }
        int fd = uplink_fd(owner, plan->provide);
        return fd < 0 ? fd : 0;
    }
    if (!plan->interface_count) {
        return 0;
    }
    if (plan->interface_count > CAP_INTERFACES || plan->network != CAP_SANDBOX ||
        plan->op == CAP_EXEC || network_grant < 0) {
        return -EPERM;
    }

    for (unsigned i = 0; i < plan->interface_count; ++i) {
        const struct cap_interface *link = &plan->interfaces[i];
        if (!link->name[0] || !memchr(link->name, 0, sizeof link->name) ||
            !memchr(link->lan, 0, sizeof link->lan)) {
            return -EINVAL;
        }
        if (link->route_count &&
            (link->route_offset < sizeof *plan || link->route_offset > bytes ||
             link->route_offset % _Alignof(struct cap_route) ||
             link->route_count > (bytes - link->route_offset) / sizeof(struct cap_route))) {
            return -EINVAL;
        }
        const struct lan *lan = *find_lan(owner, link->lan);
        if (!lan) {
            return -ENOENT;
        }
        for (unsigned j = 0; j < i; ++j) {
            const struct cap_interface *other = &plan->interfaces[j];
            const struct lan *previous = *find_lan(owner, other->lan);
            bool two_gateways = (link->gateway || lan->uplink[0]) &&
                                (other->gateway || previous->uplink[0]);
            if (!strcmp(other->name, link->name) || two_gateways) {
                return -EINVAL;
            }
        }
    }
    return 0;
}

/* 利用端を子へ渡す前にすべてのポートを確保する。接続票も管理端も
 * 起動元の sessiond だけが持ち、起動に失敗した場合は同じ経路で返す。 */
static int attach(struct deployment *d, unsigned index)
{
    struct cap_interface *link = &d->plan.interfaces[index];
    struct lan *lan = *find_lan(d->owner, link->lan);
    if (!lan) {
        return -ENOENT;
    }
    struct net_request reserve = {.method = NET_RESERVE};
    memcpy(reserve.link.name, link->name, sizeof link->name);
    reserve.link.address = link->address;
    reserve.link.mask = link->mask;
    reserve.link.mtu = link->mtu;
    reserve.link.tcp = link->tcp;
    reserve.link.udp = link->udp;
    if (lan->uplink[0] && !link->gateway) {
        link->gateway = htobe32(be32toh(lan->address) + 1);
    }
    reserve.link.router = link->gateway;

    struct net_reply reply;
    int error = request(lan->port, reserve, &reply, &d->links[index]);
    if (error) {
        return error;
    }
    link->address = reply.address;
    link->mask = lan->mask;
    struct net_request connect = {.method = NET_ATTACH, .key = reply.key};
    return request(d->network_manager, connect, NULL, NULL);
}

/* veth がすべて UP になってから静的経路を設定する。途中の状態では
 * 利用端を公開しないので、失敗時はリンクの撤去と一緒に経路も消える。 */
static int install_routes(const struct deployment *d, unsigned index)
{
    const struct cap_interface *link = &d->plan.interfaces[index];
    struct net_request route = {.method = NET_ROUTE};
    int fd = d->links[index];
    if (link->gateway) {
        route.route.gateway = link->gateway;
        int error = request(fd, route, NULL, NULL);
        if (error) {
            return error;
        }
    }
    if (!link->route_count) {
        return 0;
    }

    const void *start = d->payload + (link->route_offset - sizeof d->plan);
    const struct cap_route *entries = start;
    for (unsigned i = 0; i < link->route_count; ++i) {
        route.route.destination = entries[i].destination;
        route.route.mask = entries[i].mask;
        route.route.gateway = entries[i].gateway;
        if (!route.route.mask) {
            return -EINVAL;
        }
        int error = request(fd, route, NULL, NULL);
        if (error) {
            return error;
        }
    }
    return 0;
}

void network_close(struct deployment *d)
{
    for (unsigned i = 0; i < d->plan.interface_count; ++i) {
        if (d->links[i] >= 0) {
            struct net_request drop = {.method = NET_DISCONNECT};
            request(d->links[i], drop, NULL, NULL);
            pacha_sys_fd_close(d->links[i]);
            d->links[i] = -1;
        }
    }
    if (d->network_manager >= 0) {
        pacha_sys_fd_close(d->network_manager);
        d->network_manager = -1;
    }
}

int isolated_network(struct deployment *d)
{
    if (d->plan.provide[0]) {
        struct net_request grant = {.method = NET_PROVIDER};
        int via = uplink_fd(d->owner, d->plan.provide);
        int access;
        if (via < 0) {
            return via;
        }
        int error = request(via, grant, NULL, &access);
        return error ? error : access;
    }

    struct net_request create = {.method = NET_ISOLATE};
    int error = request(network_creator, create, NULL, &d->network_manager);
    for (unsigned i = 0; !error && i < d->plan.interface_count; ++i) {
        error = attach(d, i);
    }
    int access = -1;
    if (!error) {
        struct net_request activate = {
            .method = NET_ACTIVATE,
            .resolver = d->plan.resolver,
        };
        error = request(d->network_manager, activate, NULL, &access);
    }
    for (unsigned i = 0; !error && i < d->plan.interface_count; ++i) {
        error = install_routes(d, i);
    }
    if (error) {
        if (access >= 0) {
            pacha_sys_fd_close(access);
        }
        network_close(d);
        return error;
    }
    return access;
}
