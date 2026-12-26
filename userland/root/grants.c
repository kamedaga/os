#include "root.h"
#include "../kobox2_owner/handoff.h"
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

/* 初回の所有者が終了した後はそのキューを再利用できない。
 * 異常終了で残った sandbox も回収してから、次の起動に装置を渡す。 */
static void retire_mount(struct instance *s)
{
    struct capsule_task mount = {.task = PH_MOUNT_TASK};
    struct pacha_task_info info;
    int rc = capsule_task_inspect(&mount, &info);
    if (rc) fatal("storage.inspect", rc);
    if (info.state < PACHA_EXITING) {
        rc = capsule_task_terminate(&mount, PACHA_CANCELLED);
        if (rc && (capsule_task_inspect(&mount, &info) || info.state < PACHA_EXITING))
            fatal("storage.terminate", rc);
    }
    int result;
    rc = capsule_task_wait(&mount, PACHA_FOREVER, &result);
    if (rc) fatal("storage.wait", rc);
    s->inherit_mount = false;
}

void release(unsigned id)
{
    struct instance *s = &instances[id];
    if (s->inherit_mount && s->service.child.task >= 0) retire_mount(s);
    pool_release(&s->pool);
    for (unsigned i = 0; i < services[id].port_count; ++i) drop(&s->clients[i]);
    int error = capsule_service_close(&s->service);
    if (error) fatal("capsule.close", error);
}

static int prepare(unsigned id, struct capsule_spec *spec, int *registrations)
{
    const struct definition *d = &services[id];
    struct instance *s = &instances[id];
    for (unsigned i = 0; i <= 2; ++i) {
        uint64_t rights = i == 0 ? PACHA_R_READ | PACHA_R_WAIT : PACHA_R_WRITE;
        if (d->sessions.bytes || (i == 2 && (d->storage || d->device_fd))) rights |= PACHA_R_TRANSFER;
        int error = capsule_grant(spec, i, i, rights);
        if (error) return error;
    }
    int error;
    if (d->sessions.bytes) {
        error = pool_prepare(&s->pool, d->sessions, spec);
        if (error) return error;
    }
    if (d->virtio_input) {
        /* inputd drives the two functions directly, without a child or a
         * boot module. The function handles never reach the Linux session. */
        error = capsule_grant(spec, PACHA_BOOT_KEYBOARD, PACHA_BOOT_KEYBOARD,
                              PH_DEVICE_FUNCTION_RIGHTS);
        if (!error) error = capsule_grant(spec, PACHA_BOOT_MOUSE, PACHA_BOOT_MOUSE,
                                           PH_DEVICE_FUNCTION_RIGHTS);
        if (error) return error;
    }
    if (d->device_fd) {
        error = capsule_grant(spec, PACHA_BOOT_MODULE, PACHA_BOOT_MODULE,
                              PACHA_R_READ | PACHA_R_INSPECT);
        if (error) return error;
        error = capsule_grant(spec, d->device_fd, d->device_fd,
                              PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER);
        if (error) return error;
    }
    if (d->storage) {
        if (s->inherit_mount) {
            error = capsule_grant(spec, PH_MOUNT_TASK, PH_MOUNT_TASK, PH_MOUNT_RIGHTS);
            if (!error) error = capsule_grant(spec, PH_MOUNT_PORT, PH_MOUNT_PORT, PH_IPC_CHANNEL_RIGHTS);
            if (error) return error;
        }
        error = capsule_grant(spec, PACHA_BOOT_MODULE, PACHA_BOOT_MODULE,
                              PACHA_R_READ | PACHA_R_INSPECT);
        if (!error) error = capsule_grant(spec, PACHA_BOOT_STORAGE, PACHA_BOOT_STORAGE,
                                           PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER);
        if (error) return error;
    }
    for (unsigned i = 0; i < d->link_count; ++i) {
        const struct link *link = &d->links[i];
        int fd = instances[link->provider].clients[link->port];
        /* 管理端を子に渡さず、今回の起動専用の資格情報を持つ呼出端に置き換える。 */
        if (services[link->provider].ports[link->port].file_manager) {
            if (link->file_rights != FILE_ALLOW_POLICY) {
                spec->file_port = link->fd;
            }
            fd = file_register_with(fd, id + 1, link->file_rights, NULL);
            if (fd < 0) return fd;
            registrations[i] = fd;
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
    int registrations[MAX_PORTS];
    for (unsigned i = 0; i < d->link_count; ++i) registrations[i] = PACHA_NO_FD;
    unsigned char *image = NULL;
    int error = 0;
    if (d->path) {
        int loader = instances[d->loader].clients[d->loader_port];
        error = file_image(loader, d->path, &image, &spec.size);
        spec.elf = image;
    }
    if (!error) error = prepare(id, &spec, registrations);
    struct capsule_port ports[MAX_PORTS];
    for (unsigned i = 0; i < d->port_count; ++i) {
        const struct port *p = &d->ports[i];
        ports[i] = (struct capsule_port){
            p->fd, p->capacity, PACHA_R_TRANSFER | PACHA_R_CALL | PACHA_R_SEND | PACHA_R_WAIT | PACHA_R_INSPECT, p->rights
        };
    }
    struct instance *s = &instances[id];
    if (!error) error = capsule_service_start(&s->service, &spec, ports, s->clients, d->port_count);

    free(image);

    for (unsigned i = 0; i < d->link_count; ++i) drop(&registrations[i]);
    if (error) release(id);
    return error;
}
