#include "termd/boot_config.h"
#include "termd_service.h"
#include "vt_backend.h"

#include <pacha/abi.h>
#include <pacha/capsule.h>
#include <pacha/ipc.h>
#include <pacha/trace.h>
#include <pacha/bootstrap.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    (void)argc;
    struct termd_boot_config config;
    memset(&config, 0, sizeof(config));
    const pacha_fd_t bootstrap_fd = pacha_bootstrap_fd_from_argv(argv);
    const struct termd_boot_config *cfg = &config;
    if (bootstrap_fd < 16 ||
        pacha_fd_read(bootstrap_fd, &config, sizeof(config)) != (long)sizeof(config) ||
        cfg->magic != TERMD_BOOT_CONFIG_MAGIC ||
        cfg->size != sizeof(*cfg) ||
        cfg->tty_endpoint_fd < 16 ||
        cfg->ready_channel_fd < 16) {
        pacha_trace0(PACHA_TRACE_COMPONENT_TERMD, PACHA_TRACE_EVENT_TERMD_BOOT_CONFIG_INVALID, PACHA_TRACE_CLASS_ERROR);
        return 1;
    }

    static struct termd_linux_tty_island tty_island;
    termd_service_t service;
    termd_service_init(&service, cfg, &tty_island);

#ifdef TERMD_MODULE_DIAGNOSTICS
    /* Enable the loader's existing diagnostics only in the explicit probe
     * build; the termd linker adapter makes them independent of stream caps. */
    (void)setenv("KOBOX_TRACE_MODULES", "1", 1);
#endif
    const int island_status = termd_linux_tty_island_init(&tty_island, cfg);
    if (island_status != 0) {
        pacha_trace1(PACHA_TRACE_COMPONENT_TERMD, PACHA_TRACE_EVENT_TERMD_ISLAND_INIT, PACHA_TRACE_CLASS_ERROR, (uint64_t)island_status);
    }

    if (tty_island.ready) {
        pacha_trace6(
            PACHA_TRACE_COMPONENT_TERMD,
            PACHA_TRACE_EVENT_TERMD_TTY_STATE,
            PACHA_TRACE_CLASS_DEBUG,
            pacha_trace_name_id("modules_ready"),
            cfg->tty_endpoint_fd,
            pacha_trace_name_id(tty_island.loader_version),
            tty_island.configured_module_count,
            tty_island.loaded_module_count,
            tty_island.source_count);
    } else {
        pacha_trace6(
            PACHA_TRACE_COMPONENT_TERMD,
            PACHA_TRACE_EVENT_TERMD_TTY_STATE,
            PACHA_TRACE_CLASS_ERROR,
            pacha_trace_name_id("modules_not_ready"),
            cfg->tty_endpoint_fd,
            tty_island.configured_module_count,
            tty_island.loaded_module_count,
            (uint64_t)tty_island.load_status,
            (uint64_t)tty_island.init_status);
    }

    const int ready_status =
        island_status != 0 ? island_status :
        (tty_island.ready && tty_island.source_count != 0 ? 0 : TERMD_ERR_NODEV);
    /* The launcher stops on a failing ready reply. Publish the actual island
     * failure before that reply so it cannot hide module/bootstrap evidence. */
    if (ready_status != 0) {
        printf(
            "[termd] startup failed status=%d load=%d init=%d devpts=%d modules=%u/%u device_fd=%llu\n",
            ready_status, tty_island.load_status, tty_island.init_status,
            tty_island.devpts_status, tty_island.loaded_module_count,
            tty_island.configured_module_count,
            (unsigned long long)cfg->device_fd);
        (void)fflush(stdout);
        /* Error trace records otherwise remain process-local. Dump through
         * the native log syscall independently of the stdio transport. */
        pacha_trace_dump_ring();
    }
    const int ready_send_status =
        termd_service_send_boot_ready(&service, ready_status, tty_island.source_count);
    if (ready_send_status != 0) {
        pacha_trace2(PACHA_TRACE_COMPONENT_TERMD, PACHA_TRACE_EVENT_TERMD_BOOT_READY_SEND, PACHA_TRACE_CLASS_ERROR, (uint64_t)ready_send_status, (uint64_t)ready_status);
        return 1;
    }
    if (ready_status != 0) return 1;

    for (;;) {
        termd_vt_reap();
        if (tty_island.wake_irq_fd >= 16) {
            uint64_t next_count = 0;
            if (pacha_capsule_irq_poll(
                    tty_island.wake_irq_fd,
                    tty_island.wake_irq_count,
                    &next_count) == 0)
                tty_island.wake_irq_count = next_count;
        }
        termd_linux_tty_island_pump(&tty_island);
        struct pacha_ipc_msg request;
        struct pacha_ipc_fd fds[PACHA_IPC_MAX_TRANSFER_FDS];
        memset(&request, 0, sizeof(request));
        memset(fds, 0, sizeof(fds));
        request.fds = fds;
        request.fd_capacity = PACHA_IPC_MAX_TRANSFER_FDS;

        int status = pacha_ipc_recv(cfg->tty_endpoint_fd, &request);
        if (status == 0) {
            (void)termd_service_dispatch_request(&service, &request, fds);
            termd_service_forward_pending_tty_signals(&service);
        } else if (status != PACHA_ERR_EMPTY && status != PACHA_ERR_NOT_READY) {
            pacha_trace1(PACHA_TRACE_COMPONENT_TERMD, PACHA_TRACE_EVENT_TERMD_RECV, PACHA_TRACE_CLASS_ERROR, (uint64_t)status);
        } else {
            termd_service_forward_pending_tty_signals(&service);
        }
        /* Reaping a slave lease can make its master readable/HUP. Publish
         * that transition before sleeping, even if no new IPC arrives. */
        if (termd_linux_tty_island_reap_hangups(&tty_island) > 0)
            termd_linux_tty_island_pump(&tty_island);
        if (status == PACHA_ERR_EMPTY || status == PACHA_ERR_NOT_READY) {
            static struct pacha_service_wait_set wait_set;
            static struct pacha_fd_wait_retained retained_wait;
            static pacha_fd_t notify_fds[PACHA_SERVICE_WAIT_MAX_FDS];
            if (pacha_service_wait_init(&wait_set, (pacha_fd_t)cfg->tty_endpoint_fd) != 0)
                return 1;
            if (tty_island.wake_irq_fd >= 16 &&
                pacha_service_wait_add(
                    &wait_set,
                    tty_island.wake_irq_fd,
                    PACHA_FD_EVENT_READABLE) != 0)
                return 1;
            size_t notify_count = termd_linux_tty_island_collect_wait_sources(
                notify_fds,
                PACHA_SERVICE_WAIT_MAX_FDS - 1u -
                    (tty_island.wake_irq_fd >= 16 ? 1u : 0u));
            notify_count += termd_vt_wait_fds(notify_fds + notify_count,
                PACHA_SERVICE_WAIT_MAX_FDS - 1u - notify_count -
                (tty_island.wake_irq_fd >= 16 ? 1u : 0u));
            for (size_t i = 0; i < notify_count; ++i) {
                if (pacha_service_wait_add(
                        &wait_set, notify_fds[i], PACHA_FD_EVENT_HANGUP) != 0)
                    return 1;
            }
            if(termd_vt_add_wait_sources(&wait_set)!=0) return 1;
            const int wait_status =
                pacha_service_wait_retained(&wait_set, &retained_wait, PACHA_FD_WAIT_FOREVER);
            pacha_trace3(
                PACHA_TRACE_COMPONENT_TERMD,
                PACHA_TRACE_EVENT_TERMD_TTY_STATE,
                PACHA_TRACE_CLASS_DEBUG,
                pacha_trace_name_id("wait"),
                notify_count,
                (uint64_t)wait_status);
            if (termd_linux_tty_island_reap_hangups(&tty_island) > 0)
                termd_linux_tty_island_pump(&tty_island);
        }
    }
}
