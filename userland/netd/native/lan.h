#pragma once
#include "../include/netd/socket.h"
#include <stdbool.h>

/* 通知端は readiness を通知するだけで要求を受け付けない。 */
enum role {
    BOOT,
    CREATOR,
    ACCESS,
    MANAGER,
    LAN,
    RESERVATION,
    UPLINK,
    PROVIDER,
    SOCKET_NOTICE,
    TUN_NOTICE,
};

struct uplink_state {
    uint32_t address;
    uint32_t mask;
    uint32_t dns;
};

struct resource {
    struct resource *next;
    struct resource *via;
    struct kobox_uplink *uplink;
    uint64_t cookie;
    int port;
    int space;
    int socket;
    struct net_key key;
    enum role role;
    bool active;
    int lan;
    int index;
    struct kobox_lan_port config;
    struct kobox_gateway *gateway;
    uint32_t resolver;
};

extern struct resource *resources;

int publish_endpoint(struct resource initial, struct net_reply *reply);
int network_manage(struct resource *endpoint, const struct net_request *request,
                   struct net_reply *reply, int *client);
void network_release(struct resource *endpoint);

int gateway_configure(struct resource *lan, const struct net_request *request);
void gateway_stop(struct resource *lan);
void gateway_refresh(const struct resource *via);
void gateway_offline(struct resource *via);
int gateway_online(struct resource *via);
uint32_t gateway_dns(int space);
bool gateway_reserved(const struct kobox_gateway *gateway, uint32_t address);
void gateway_forget(const struct resource *port);

int uplink_create(int memory, struct net_reply *reply, int *client);
void uplink_release(struct resource *via);
int uplink_state(const struct resource *via, struct uplink_state *state);
void lease_changed(void);

void tunnel_close(struct resource *stream);
int tunnel_request(struct resource *access, struct resource *stream,
                   struct net_reply *reply, int *client);
