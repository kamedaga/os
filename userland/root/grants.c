#include "root.h"
#include "../filed/include/filed/client.h"
#include "../kobox2_adapter/device_authority.h"
#include <stdlib.h>
#include <pacha/channel.h>

static void drop(int *fd)
{
    if (*fd < 0) return;
    int error = pacha_sys_fd_close(*fd);
    if (error) fatal("fd.close", error);
    *fd = PACHA_NO_FD;
}

void release(unsigned id)
{
    struct instance *s = &instances[id];
    pool_release(&s->pool);
    drop(&s->pool.job);
    drop(&s->pool.factory);
    drop(&s->ready);
    for (unsigned i = 0; i < services[id].port_count; ++i) drop(&s->clients[i]);
    int error = capsule_close(&s->child);
    if (error) fatal("capsule.close", error);
}

static int prepare(unsigned id, struct capsule_spec *spec, int *servers)
{
    const struct definition *d = &services[id];
    struct instance *s = &instances[id];
    struct pacha_alloc event = {
        .create = {PACHA_NO_FD, 0, PACHA_R_TRANSFER | PACHA_R_READ | PACHA_R_WAIT | PACHA_R_WRITE}
    };
    s->ready = pacha_sys_io_event(event);
    if (s->ready < 0) return s->ready;

    for (unsigned i = 0; i <= 2; ++i) {
        uint64_t rights = i == 0 ? PACHA_R_READ : PACHA_R_WRITE;
        if (d->sessions.bytes || (i == 2 && d->storage)) rights |= PACHA_R_TRANSFER;
        int error = capsule_grant(spec, i, i, rights);
        if (error) return error;
    }
    int error = capsule_grant(spec, s->ready, PACHA_READY_FD, PACHA_R_WRITE);
    if (error) return error;

    if (d->sessions.bytes) {
        error = pool_prepare(&s->pool, d->sessions, spec);
        if (error) return error;
    }
    if (d->storage) {
        error = capsule_grant(spec, PACHA_BOOT_MODULE, PACHA_BOOT_MODULE,
                              PACHA_R_READ | PACHA_R_INSPECT);
        if (!error) error = capsule_grant(spec, PACHA_BOOT_STORAGE, PACHA_BOOT_STORAGE,
                                           PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER);
        if (error) return error;
    }
    for (unsigned i = 0; i < d->port_count; ++i) {
        const struct port *p = &d->ports[i];
        struct pacha_pair pair;
        error = ipc_pair(p->capacity, PACHA_R_TRANSFER | PACHA_R_CALL | PACHA_R_SEND | PACHA_R_WAIT,
                         PACHA_R_TRANSFER | p->rights, &pair);
        if (error) return error;
        s->clients[i] = pair.first;
        servers[i] = pair.second;
        error = capsule_grant(spec, pair.second, p->fd, p->rights);
        if (error) return error;
    }
    for (unsigned i = 0; i < d->link_count; ++i) {
        const struct link *link = &d->links[i];
        int fd = instances[link->provider].clients[link->port];
        /* 管理端を子に渡さず、今回の起動専用の資格情報を持つ呼出端に置き換える。 */
        if (services[link->provider].ports[link->port].file_manager) {
            fd = file_register(fd, id + 1);
            if (fd < 0) return fd;
            servers[d->port_count + i] = fd;
        }
        error = capsule_grant(spec, fd, link->fd, link->rights);
        if (error) return error;
    }
    return 0;
}

int launch(unsigned id, unsigned cpus)
{
    const struct definition *d = &services[id];
    struct capsule_spec spec = {
        .name = d->name, .elf = d->image, .size = d->bytes,
        .cpu = d->cpu < 0 ? id % cpus : (unsigned)d->cpu, .self_rights = d->self,
    };
    int servers[MAX_PORTS];
    for (unsigned i = 0; i < d->port_count + d->link_count; ++i) servers[i] = PACHA_NO_FD;
    unsigned char *image = NULL;
    int error = 0;
    if (d->path) {
        int loader = instances[d->loader].clients[d->loader_port];
        error = file_image(loader, d->path, &image, &spec.size);
        spec.elf = image;
    }
    if (!error) error = prepare(id, &spec, servers);
    if (!error) error = capsule_spawn(&spec, &instances[id].child);

    free(image);

    /* 親が受信端を持ち続けると、提供者が死んでも呼出側にCLOSEDが届かない。 */
    for (unsigned i = 0; i < d->port_count + d->link_count; ++i) drop(&servers[i]);
    if (error) release(id);
    return error;
}
