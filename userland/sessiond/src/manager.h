#ifndef SESSIOND_MANAGER_H
#define SESSIOND_MANAGER_H
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include "../include/boot.h"
#include "../include/session.h"
#include "../../lpr_supervisor/include/lpr_supervisor/session.h"

struct profile {
    const char *name;
    const unsigned char *image;
    struct lprs_start init;
    struct pacha_budget supervisor, workload;
    uint64_t timeout_ns, stop_ns;
};

extern const struct profile profiles[];
extern const unsigned profile_count;
extern const unsigned char supervisor_image[];
extern const size_t supervisor_bytes;

struct session {
    struct session *next;
    const struct profile *profile;
    uint64_t id, deadline;
    enum session_state state;
    struct capsule child;
    int ready, factory, supervisor, workload, job, members;
};

enum notification { CONTROL, READY, SUPERVISOR_EXIT, SESSION_EXIT };

uint64_t now(void);
void check(int status, const char *operation);
int watch(int set, int fd, unsigned condition, uint64_t id, enum notification event);
int launch(int set, struct session *s);
void terminate(struct session *s, int reason);
void collect(struct session *s);
#endif
