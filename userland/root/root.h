#ifndef ROOT_H
#define ROOT_H
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <stdbool.h>
#include "../filed/include/filed/wire.h"

struct pool {
    struct capsule env;
    struct capsule_placement placement;
};

int pool_prepare(struct pool *, struct pacha_budget, struct capsule_spec *);
void pool_release(struct pool *);

enum { MAX_SERVICES = PACHA_BATCH - 1, MAX_PORTS = PACHA_BATCH - 5 };
#define MS UINT64_C(1000000)

/* 生成された表の添字は依存順。接続先は必ず自分より前にある。 */
struct port { unsigned fd, capacity; uint64_t rights; bool file_manager; };
struct link { unsigned fd, provider, port; uint64_t rights; unsigned file_rights; };
struct definition {
    const char *name;
    const unsigned char *image;
    size_t bytes;
    const char *path;
    unsigned loader, loader_port;
    bool storage, virtio_input;
    int device_fd;
    struct pacha_budget sessions;
    int cpu;
    uint64_t self;
    unsigned after, connected;
    unsigned timeout_ms, attempts, window_ms, delay_ms;
    unsigned port_count, link_count;
    struct port ports[MAX_PORTS];
    struct link links[MAX_PORTS];
};
extern const struct definition services[];
extern const bool stop_when_ready;
extern const unsigned service_count, shutdown_ms;

enum state { PENDING, STARTING, READY, STOPPING, DISABLED };
struct instance {
    enum state state;
    struct capsule_service service;
    struct pool pool;
    int clients[MAX_PORTS];
    uint64_t deadline, window_start;
    unsigned retries;
    bool retry_after_stop, inherit_mount;
};
extern struct instance instances[MAX_SERVICES];

int launch(unsigned id, unsigned cpus);
void release(unsigned id);
uint64_t now(void);
void supervise(unsigned cpus);
_Noreturn void fatal(const char *operation, int error);
#endif
