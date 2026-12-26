#pragma once
#include "local.h"

enum { FILES, TERMINAL, NETWORK, CUSTOM, MAX_NODES = CUSTOM + CAP_SERVICES };

struct node {
    struct capsule_service service;
    int client;
    const unsigned char *elf;
    size_t size;
    const char *name;
};

/* 一つの sessiond で同じ実効 UID の要求だけが名前を共有する。
 * ログイン数によらず、最後の資源を返した時点で表も解放する。 */
struct user_resources {
    struct user_resources *next;
    uint32_t uid;
    struct deployment *deployments;
    struct lan *lans;
    struct outlet *outlets;
};

struct deployment {
    struct user_resources *owner;
    struct deployment *next;
    struct session *session;
    struct local_manager local;
    int child_control;
    int plain;
    struct profile profile;
    struct file_credentials *identity;
    struct cap_plan plan;
    struct node nodes[MAX_NODES];
    uint32_t dependencies[MAX_NODES], pending, ready;
    int files, terminal, network;
    int network_manager;
    int provider_revoked;
    int links[CAP_INTERFACES];
    unsigned char *payload;
};

int describe(const struct user_resources *owner, struct cap_plan *p);
int describe_links(const struct deployment *d, char *out, size_t capacity);
struct net_request;
struct net_reply;
int network_request(int fd, struct net_request query, int memory,
                    struct net_reply *result, int *received);
int uplink_prepare(void);
int uplink_command(struct user_resources *owner, struct cap_plan *plan);
void network_revoke_uplink(struct user_resources *owner, const char *name);
int uplink_fd(const struct user_resources *owner, const char *name);
int lan_command(struct user_resources *owner, struct cap_plan *plan);
int validate_network(struct user_resources *owner, const struct cap_plan *plan, size_t bytes);
int isolated_network(struct deployment *d);
void network_close(struct deployment *d);
