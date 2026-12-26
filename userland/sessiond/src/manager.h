#ifndef SESSIOND_MANAGER_H
#define SESSIOND_MANAGER_H
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include "../include/boot.h"
#include "../include/session.h"
#include "../include/transport.h"
#include "../../lpr_supervisor/include/lpr_supervisor/session.h"

struct provider {
    const char *name;
    const unsigned char *image;
    size_t bytes;
    unsigned port, capacity;
    uint64_t self;
};

struct profile {
    int desktop;
    struct provider service;
    const char *name;
    const unsigned char *image;
    struct lprs_start init;
    struct pacha_budget supervisor, workload;
    uint64_t timeout_ns, stop_ns;
};

extern const struct profile profiles[];
extern const unsigned desktop_entry;
extern const unsigned profile_count;
extern const unsigned char supervisor_image[];
extern const size_t supervisor_bytes;

extern int network_grant;
extern int network_creator;
int network_prepare(void);

struct session {
    struct session *next;
    struct deployment *deployment;
    const unsigned char *packed;
    struct capsule_placement parent;
    int control, output, diagnostic, shared_budget;
    int network;
    const struct profile *profile;
    uint64_t id, deadline;
    enum session_state state;
    struct capsule env, workload;
    struct capsule_service supervisor, provider;
    int supervisor_factory;
    int pending_reply, client;
};

enum notification { CONTROL, READY, SUPERVISOR_EXIT, SESSION_EXIT, PROVIDER_READY, PROVIDER_EXIT, COMMAND };
enum { LOCAL_READY = 8, LOCAL_EXIT, QUERY, SERVICE_EVENT = 12, COOKIE_BITS = 6, COOKIE_MASK = (1 << COOKIE_BITS) - 1 };

uint64_t now(void);
void check(int status, const char *operation);
int watch(int set, int fd, unsigned condition, uint64_t id, enum notification event);
int prepare(int set, struct session *s);
int launch(int set, struct session *s, int input, int files, int terminal);
void terminate(struct session *s, int reason);
void collect(struct session *s);

extern struct session *sessions;
extern int events;
struct session *new_session(const struct profile *p);
int reserve_files(unsigned extra);
void deployment_request(struct ipc_inbox *box, int query);
void deployment_event(struct session *s, unsigned event);
void deployment_submit(struct ipc_inbox *box);
void deployment_close(struct session *s);
void deployment_started(struct session *s);
void deployment_fail(struct session *s, int reason);
#endif
