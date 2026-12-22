#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>

#include "filed/runtime.h"
#include "filed/storage_owner.h"
#ifdef FILED_SUBSCRIPTION
#include <pacha/capsule.h>
#include "storage_discovery.h"
#else
#include "filed/live_bootstrap.h"
#include "filed/pager.h"
#include "pacha/ipc.h"
#endif

int main(int argc, char **argv)
{
    static filed_runtime_t runtime;
    int status;

    (void)argc;
#ifndef FILED_SUBSCRIPTION
    (void)setenv("KOBOX_DAEMON_NAME", "filed", 1);
#endif
    filed_runtime_init(&runtime);

    status = filed_runtime_bootstrap(&runtime, argv);
    if (status != 0) {
        printf("[filed] fatal stage=bootstrap status=%d\n", status);
        fflush(stdout);
        return 1;
    }

#ifdef FILED_SUBSCRIPTION
    struct storage_pci pci;
    int discovery = storage_identify(&pci);
#endif
    status = filed_runtime_mount_root(&runtime);
#ifdef FILED_SUBSCRIPTION
    if (!status && !discovery) discovery = storage_publish(&runtime, &pci);
    if (discovery) fprintf(stderr, "filed: storage discovery failed (%d)\n", discovery);
    if (!status)
        status = filed_runtime_serve(&runtime);
    filed_snapshot_cache_clear(&runtime.snapshots);
    int stopped = filed_storage_owner_destroy(runtime.storage);
    if (status || stopped) {
        fprintf(stderr, "filed: service failed (%d), storage stop (%d)\n", status, stopped);
        return 1;
    }
    fprintf(stderr, "filed: rootfs unmounted\n");
    return 0;
#else
    if (status != 0) {
        printf("[filed] fatal stage=mount-root status=%d\n", status);
        fflush(stdout);
        return 1;
    }
    status = filed_pager_start(&runtime);
    if (status != 0) {
        printf("[filed] fatal stage=pager-start status=%d\n", status);
        fflush(stdout);
        return 1;
    }
#ifdef FILED_INTERNAL_MICROBENCH
    extern int filed_internal_microbench(filed_runtime_t *);
    if (filed_internal_microbench(&runtime))
        return 1;
#ifdef FILED_INTERNAL_RING_ONLY
    return 0;
#endif
#endif
    printf("[filed] ready\n");
    fflush(stdout);
    if (runtime.live_root) {
        const struct pacha_ipc_msg ready = {.word0 = FILED_LIVE_READY_MAGIC};
        status = pacha_ipc_send(runtime.live_ready_fd, &ready);
        (void)pacha_fd_close(runtime.live_ready_fd);
        runtime.live_ready_fd = -1;
        if (status != 0) {
            printf("[filed] fatal stage=live-ready status=%d\n", status);
            fflush(stdout);
            return 1;
        }
    }

    status = filed_runtime_serve(&runtime);
    printf("[filed] fatal stage=serve status=%d\n", status);
    fflush(stdout);
    return 1;
#endif
}
