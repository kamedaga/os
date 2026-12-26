#include "root.h"
#include "../kobox2_owner/handoff.h"
#include <stdio.h>
#include <stdlib.h>

struct instance instances[MAX_SERVICES];

_Noreturn void fatal(const char *operation, int error)
{
    fprintf(stderr, "root: %s failed (%d)\n", operation, error);
    exit(1);
}

uint64_t now(void)
{
    struct pacha_time time;
    int error = pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &time);
    if (error) fatal("time.read", error);
    return time.ns;
}

int main(void)
{
    struct pacha_system_info info;
    int error = pacha_sys_system_info(&info);
    if (error) fatal("system.info", error);
    /* 常駐する監督FD・送信端に、同時に1件だけ作る受信端とロード用FDを足す。 */
    unsigned capacity = 8 + 2 * service_count + 3;
    unsigned peak = 0;
    for (unsigned i = 0; i < service_count; ++i) {
        struct instance *s = &instances[i];
        s->service = (struct capsule_service)CAPSULE_SERVICE_INIT;
        s->pool.env = (struct capsule)CAPSULE_INIT;
        if (services[i].sessions.bytes) capacity += 2;
        for (unsigned j = 0; j < services[i].port_count; ++j) s->clients[j] = PACHA_NO_FD;
        capacity += services[i].port_count;
        if (services[i].device_fd) ++capacity;
        if (services[i].virtio_input) capacity += 2;
        if (services[i].storage) {
            struct pacha_fd_info task;
            s->inherit_mount = !pacha_sys_fd_inspect(PH_MOUNT_TASK, &task) && task.type == PACHA_TASK;
            capacity += s->inherit_mount ? 4 : 2;
        }
        unsigned temporary = services[i].port_count + services[i].link_count;
        if (temporary > peak) peak = temporary;
    }
    struct pacha_table_info before, after;
    error = pacha_sys_fd_table((struct pacha_value){capacity + peak}, &before);
    if (error) fatal("fd.table", error);

    supervise(info.cpus);
    error = pacha_sys_fd_table((struct pacha_value){0}, &after);
    if (error) fatal("fd.table", error);
    /* 監督終了時にはbootstrapから受け取った準備通知FDも返却済み。 */
    if (before.free + 1 != after.free) fatal("FD accounting", PACHA_BUSY);
    fprintf(stderr, "root: stopped, all service FDs released\n");
    return 0;
}
