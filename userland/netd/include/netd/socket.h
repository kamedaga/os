#pragma once
#include "../../../../kobox2/linux-sandbox/kobox/boot/net_socket.h"
#include "../../../../kobox2/linux-sandbox/kobox/boot/net_gateway.h"
#include <pacha/channel.h>

enum net_method {
    NET_SOCKET,
    NET_RESOLVER,
    NET_ISOLATE,
    NET_NEW_LAN,
    NET_RESERVE,
    NET_ATTACH,
    NET_ACTIVATE,
    NET_DISCONNECT,
    NET_REVOKE,
    NET_INITIAL_ACCESS,
    NET_CREATOR,
    NET_LINK_STATUS,
    NET_ROUTE,
    NET_NEW_UPLINK,
    NET_ADD_RULE,
    NET_ENABLE,
    NET_PHYSICAL,
    NET_PROVISION,
    NET_PROVIDER,
    NET_EXIT_STATUS,
};

struct net_key {
    uint64_t high, low;
};

/* Supervisor は送信元を識別し、操作ごとに現在の資格情報を添付する。
 * ソケットを識別する値は同一の接続先でだけ有効。 */
struct net_request {
    int32_t op, method;
    uint32_t resolver;
    union {
        struct net_key key;
        struct kobox_lan_port link;
        struct kobox_ip_rule rule;
        struct {
            uint32_t destination, mask, gateway;
        } route;
    };
};

_Static_assert(sizeof(struct net_request) <= PACHA_IPC_BYTES, "network request exceeds IPC capacity");

struct net_reply {
    int32_t result;
    union {
        uint32_t dns;
        uint32_t address;
    };
    struct net_key key;
};

#define NET_MEMORY (PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER)
#define NET_NOTICE (PACHA_R_WAIT | PACHA_R_TRANSFER | PACHA_R_INSPECT | PACHA_R_DUP)
#define NET_WINDOW ((sizeof(struct kobox_net_message) + 4095) & ~4095UL)
