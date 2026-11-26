#include "../../gpud/pressure_owner.h"
/* SPDX-License-Identifier: MIT */
#include "kobox2_nic.h"
#include "wifi_control.h"
#include "boot/wifi_control.h"
#include "kobox2_frame_client.h"
#include "kobox2_package.h"
#include "link.h"
#include "link_namespace.h"
#include "netd_internal.h"
#include "status_file.h"
#include <kobox2/module_progress.h>
#include "../../gpud/bootstrap.h"
#include "../../gpud/launch.h"
#include "../../kobox2_owner/boot.h"
#include "../../gpud/lifecycle.h"
#include "../../gpud/process.h"
#include "../../kobox2_adapter/sandbox_config.h"

#include <pacha/capsule.h>
#include <pacha/ipc.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { NETD_RESOURCE_SET_ID = 1, NETD_SANDBOX_ID = 1 };
#ifndef NETD_NET_RX_CONTROL
#define NETD_NET_RX_CONTROL 0
#endif

struct nic_generation {
    uint64_t id;
    uint64_t association_sequence;
    uint64_t last_probe_ns;
    struct pacha_ipc_channel_pair management;
    struct ph_ipc ipc;
    struct gpud_native_launch launch;
    struct gpud_process_watch watch;
    struct gpud_lifecycle lifecycle;
    struct netd_kobox2_frame_client frames;
};

static struct {
    struct netd_kobox2_package package;
    kb2_controller_t *controller;
    struct nic_generation generation;
    uint8_t initial_mac[6];
    uint32_t initial_mtu;
    int started;
    int failed;
    int more_rx;
    uint64_t rx_drops;
    struct kobox_linux_net_rx_stats rx_stats;
} nic;
static struct netd_nic_diagnostic diagnostic;
static const struct netd_boot_config *status_config;

const struct netd_nic_diagnostic *netd_kobox2_nic_diagnostic(void)
{ return &diagnostic; }

static void nic_progress(unsigned step, const char *phase)
{
    diagnostic.step = step;
    diagnostic.detail = 0;
    netd_status_file_progress(status_config, phase);
}

static int nic_failure(unsigned step, int status, int detail,
    unsigned loaded, unsigned pci_bound)
{
    diagnostic = (struct netd_nic_diagnostic){.step = step,
        .detail = detail, .loaded = loaded, .pci_bound = pci_bound};
    return status;
}

static void nic_poll(void *context);

static void *controller_allocate(void *context, size_t size)
{ (void)context; return malloc(size); }

static void controller_deallocate(void *context, void *pointer, size_t size)
{ (void)context; (void)size; free(pointer); }

static int wait_readable(pacha_fd_t fd, pacha_fd_t process_fd)
{
    struct pacha_pollfd events[2] = {
        {.fd = fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
        {.fd = process_fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
    };
    long result = pacha_fd_wait_many(events, 2, PACHA_FD_WAIT_FOREVER);
    /* A sandbox can publish a failure packet immediately before exit. Read
     * that packet first when both descriptors become ready together. */
    if (result > 0 && (events[0].revents & PACHA_FD_EVENT_READABLE)) return 0;
    if (events[1].revents) return -EPIPE;
    return -EIO;
}

static int wait_process(pacha_fd_t process_fd)
{
    struct pacha_pollfd event = {.fd = process_fd,
        .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
    long result = pacha_fd_wait_many(&event, 1, PACHA_FD_WAIT_FOREVER);
    return result > 0 && event.revents ? 0 : -EIO;
}

static int complete_action(kb2_controller_t *controller,
    kb2_action_type_t type, uint64_t resource, uint64_t sandbox)
{
    const kb2_action_t *action = kb2_controller_pending_action(controller);
    if (!action || kb2_action_type(action) != type) return -EINVAL;
    return kb2_controller_complete_action(controller, kb2_action_generation(action),
        kb2_action_token(action), KB2_STATUS_OK, resource, sandbox) == KB2_STATUS_OK ?
        0 : -EIO;
}

static int nic_send(void *context, const void *frame, size_t length)
{
    struct nic_generation *current = context;
    int result = netd_kobox2_frame_write(&current->frames, &current->ipc,
        current->launch.process.fd, frame, length);
    if (result == -EPIPE) (void)netd_link_set_carrier(current->id, 0);
    return result;
}

static void nic_sandbox_progress(const struct gpud_lifecycle *lifecycle)
{
    const unsigned phase = lifecycle->progress_phase;
    const unsigned index = lifecycle->progress_module_index;
    char message[80];
    switch (phase) {
    case KOBOX_MODULE_PROGRESS_PCI_PREPARE:
        (void)snprintf(message, sizeof(message), "Linux PCI bridge, DMA and IRQ setup");
        break;
    case KOBOX_MODULE_PROGRESS_PCI_READY:
        (void)snprintf(message, sizeof(message), "Linux PCI bridge, DMA and IRQ ready");
        break;
    case KOBOX_MODULE_PROGRESS_MODULE_BEGIN:
    case KOBOX_MODULE_PROGRESS_MODULE_FAILED: {
        kb2_closure_manifest_artifact_t artifact;
        if (index + 1 >= nic.package.artifact_count ||
            kb2_closure_manifest_artifact(&nic.package.decoded, index + 1,
                &artifact) != KB2_PROTOCOL_OK) {
            (void)snprintf(message, sizeof(message),
                "Linux module index=%u phase=%u", index, phase);
            break;
        }
        const int name_length = (int)(artifact.namespace_name.length < 28 ?
            artifact.namespace_name.length : 28);
        if (phase == KOBOX_MODULE_PROGRESS_MODULE_BEGIN)
            (void)snprintf(message, sizeof(message),
                "Linux init_module %u/%zu %.*s",
                index + 1, nic.package.artifact_count - 1,
                name_length, artifact.namespace_name.data);
        else
            (void)snprintf(message, sizeof(message),
                "Linux init_module %u/%zu %.*s failed=%d",
                index + 1, nic.package.artifact_count - 1,
                name_length, artifact.namespace_name.data,
                lifecycle->progress_status);
        break;
    }
    case KOBOX_MODULE_PROGRESS_MODULES_LOADED:
        diagnostic.loaded = index;
        (void)snprintf(message, sizeof(message),
            "Linux modules loaded=%u", index);
        break;
    case KOBOX_MODULE_PROGRESS_PROBE_WAIT:
        (void)snprintf(message, sizeof(message), "Linux wait_for_device_probe");
        break;
    case KOBOX_MODULE_PROGRESS_PROBE_BOUND:
        diagnostic.pci_bound = 1;
        (void)snprintf(message, sizeof(message), "Linux PCI driver bound");
        break;
    case KOBOX_MODULE_PROGRESS_NET_OPEN:
        (void)snprintf(message, sizeof(message), "Linux net port setup begin");
        break;
    case KOBOX_MODULE_PROGRESS_NET_ALLOCATED:
        (void)snprintf(message, sizeof(message), "Linux net frame buffers allocated");
        break;
    case KOBOX_MODULE_PROGRESS_NET_RTNL_WAIT:
        (void)snprintf(message, sizeof(message), "Linux waiting for RTNL lock");
        break;
    case KOBOX_MODULE_PROGRESS_NET_RTNL_HELD:
        (void)snprintf(message, sizeof(message), "Linux RTNL lock acquired");
        break;
    case KOBOX_MODULE_PROGRESS_NET_DEVICE_FOUND:
        (void)snprintf(message, sizeof(message), "Linux PCI net_device found");
        break;
    case KOBOX_MODULE_PROGRESS_NET_DRIVER_OPEN:
        (void)snprintf(message, sizeof(message), "Linux calling NIC driver ndo_open");
        break;
    case KOBOX_MODULE_PROGRESS_NET_DRIVER_OPENED:
        (void)snprintf(message, sizeof(message),
            "Linux NIC driver ndo_open returned=%d",
            lifecycle->progress_status);
        break;
    case KOBOX_MODULE_PROGRESS_NET_DMA_MAPS:
        (void)snprintf(message, sizeof(message),
            "Linux NIC open DMA maps attempted=%u published=%d",
            index, lifecycle->progress_status);
        break;
    case KOBOX_MODULE_PROGRESS_NET_DMA_FAILURE:
        (void)snprintf(message, sizeof(message),
            "Linux NIC open DMA map failures=%u last_error=%d",
            index, lifecycle->progress_status);
        break;
    case KOBOX_MODULE_PROGRESS_NET_DMA_FAILURE_DETAIL:
        (void)snprintf(message, sizeof(message),
            "Linux NIC last DMA failure bytes=%u error=%d",
            index, lifecycle->progress_status);
        break;
    case KOBOX_MODULE_PROGRESS_NET_FREE_PAGES:
        (void)snprintf(message, sizeof(message),
            "Linux RAM free pages before=%d after=%u",
            lifecycle->progress_status, index);
        break;
    case KOBOX_MODULE_PROGRESS_NET_PACKET_ATTACHED:
        (void)snprintf(message, sizeof(message), "Linux Ethernet capture attached");
        break;
    case KOBOX_MODULE_PROGRESS_NET_READY:
        (void)snprintf(message, sizeof(message), "Linux net_device ready");
        break;
    case KOBOX_MODULE_PROGRESS_LIFECYCLE_READY:
        (void)snprintf(message, sizeof(message), "Linux lifecycle READY send");
        break;
    default:
        return;
    }
    diagnostic.step = NETD_NIC_STEP_LIFECYCLE;
    diagnostic.detail = 0;
    netd_status_file_kobox_progress(status_config, message);
}

static int start_generation(void)
{
    struct nic_generation *current = &nic.generation;
    diagnostic = (struct netd_nic_diagnostic){0};
    memset(current, 0, sizeof(*current));
    current->id = kb2_controller_generation(nic.controller);
    current->management = (struct pacha_ipc_channel_pair){.a = -1, .b = -1};
    const uint64_t generation = current->id;
    nic_progress(NETD_NIC_STEP_RESOURCE, "bind PCI resource grant");
    int error = netd_kobox2_package_bind(&nic.package, generation);
    if (!error)
        error = complete_action(nic.controller, KB2_ACTION_ALLOCATE_RESOURCES,
            NETD_RESOURCE_SET_ID, 0);
    if (error) return nic_failure(NETD_NIC_STEP_RESOURCE, error, error, 0, 0);

    struct ph_sandbox_config sandbox_config = {.size = sizeof(struct ph_sandbox_config),
        .identity = nic.package.identity,
        .artifact_count = nic.package.artifact_count, .resource_count = 1,
        .device = nic.package.device};
    struct gpud_launch_blob firmware_blob = {0};
    if (nic.package.wireless) {
        sandbox_config.ram_bytes = 512u << 20;
        sandbox_config.log_endpoint_fd = status_config->log_endpoint_fd >= 16 ?
            PH_SANDBOX_LOG_FD : 0;
        sandbox_config.firmware_address = PH_SANDBOX_FIRMWARE_ADDRESS;
        sandbox_config.firmware_size = nic.package.firmware.size;
        memcpy(sandbox_config.firmware_sha256, nic.package.firmware_sha256, 32);
        firmware_blob = (struct gpud_launch_blob){.bytes = nic.package.firmware.data,
            .size = nic.package.firmware.size, .address = PH_SANDBOX_FIRMWARE_ADDRESS};
    }
    const struct ph_owner_boot_config start = {.controller = nic.controller,
        .launch = &current->launch, .ipc = &current->ipc,
        .management = &current->management, .watch = &current->watch,
        .lifecycle = &current->lifecycle,
        .resource_set_id = NETD_RESOURCE_SET_ID, .sandbox_id = NETD_SANDBOX_ID,
        .sandbox_config = &sandbox_config, .image = nic.package.sandbox,
        .image_size = nic.package.sandbox_size,
        .extra_blobs = nic.package.wireless ? &firmware_blob : NULL,
        .extra_blob_count = nic.package.wireless ? 1 : 0,
        .items = nic.package.items, .artifact_count = nic.package.artifact_count,
        .resource_count = 1,
        .log_endpoint_fd = nic.package.wireless && status_config->log_endpoint_fd >= 16 ?
            (pacha_fd_t)status_config->log_endpoint_fd : -1};
    struct ph_owner_boot boot = {0};
    nic_progress(NETD_NIC_STEP_SANDBOX_LAUNCH, "start shared sandbox boot sequence");
    kb2_status_t step_status = ph_owner_boot_begin(&boot, &start);
    if (step_status != KB2_STATUS_OK)
        return nic_failure(NETD_NIC_STEP_SANDBOX_LAUNCH, -EIO,
            boot.native_error ? boot.native_error : (int)step_status, 0, 0);
    while (boot.phase != PH_OWNER_BOOT_COMPLETE) {
        kb2_status_t status = ph_owner_boot_step(&boot);
        if (status != KB2_STATUS_OK && status != KB2_STATUS_ACTION_PENDING)
            return nic_failure(NETD_NIC_STEP_TRANSFER, -EIO,
                boot.native_error ? boot.native_error : (int)status, 0, 0);
    }
    nic_progress(NETD_NIC_STEP_LIFECYCLE, "wait for sandbox Linux modules and NIC probe");
    unsigned observed_progress = 0;
    for (;;) {
        kb2_status_t status = gpud_lifecycle_ready(&current->lifecycle);
        if (status == KB2_STATUS_OK) break;
        if (status != KB2_STATUS_ACTION_PENDING) {
            int failure = nic_failure(NETD_NIC_STEP_LIFECYCLE, -EIO,
                current->lifecycle.native_error ?
                    current->lifecycle.native_error : (int)status,
                current->lifecycle.failure_loaded,
                current->lifecycle.failure_pci_bound);
            diagnostic.source = current->lifecycle.failure_source;
            diagnostic.line = current->lifecycle.failure_line;
            diagnostic.fault = current->lifecycle.failure_fault;
            diagnostic.fault_vector = current->lifecycle.failure_vector;
            diagnostic.fault_error_code = current->lifecycle.failure_error_code;
            diagnostic.fault_core_relative = current->lifecycle.failure_core_relative;
            diagnostic.fault_ip = current->lifecycle.failure_ip;
            diagnostic.fault_address = current->lifecycle.failure_address;
            return failure;
        }
        if (current->lifecycle.progress_count != observed_progress) {
            observed_progress = current->lifecycle.progress_count;
            nic_sandbox_progress(&current->lifecycle);
            continue;
        }
        int waited = wait_readable(current->ipc.fd, current->launch.process.fd);
        if (waited)
            return nic_failure(NETD_NIC_STEP_LIFECYCLE, -EIO,
                waited, 0, 0);
    }
    static pacha_fd_t pressure_liveness = -1;
    error = gpud_export_pressure(&current->ipc, current->launch.process.fd, &pressure_liveness);
    if (error) return error;
    nic_progress(NETD_NIC_STEP_FRAME_ATTACH, "attach shared network frame transport");
    error = netd_kobox2_frame_open(&current->frames, &current->ipc,
        current->launch.process.fd, generation);
    if (error) return nic_failure(NETD_NIC_STEP_FRAME_ATTACH, error, error, 0, 0);
    struct kobox_linux_net_info info = {0};
    nic_progress(NETD_NIC_STEP_FRAME_INFO, "read NIC MAC, MTU and carrier");
    error = netd_kobox2_frame_info(&current->frames, &current->ipc,
        current->launch.process.fd, &info);
    if (error) return nic_failure(NETD_NIC_STEP_FRAME_INFO, error, error, 0, 0);
    /* libuinet is initialized once per netd process. A replacement driver
     * generation must retain the interface identity that stack owns. */
    if (generation == 1) {
        memcpy(nic.initial_mac, info.mac, sizeof(nic.initial_mac));
        nic.initial_mtu = info.mtu;
    } else if (memcmp(nic.initial_mac, info.mac, sizeof(nic.initial_mac)) ||
               nic.initial_mtu != info.mtu) {
        return nic_failure(NETD_NIC_STEP_LINK_ATTACH, -EXDEV, -EXDEV, 0, 0);
    }
    struct netd_link_info link_info = {.generation = generation,
        .interface_id = NETD_LINK_ID_PRIMARY, .mtu = info.mtu,
        .carrier = info.carrier};
    memcpy(link_info.mac, info.mac, sizeof(link_info.mac));
    const struct netd_link_ops ops = {.send = nic_send, .poll = nic_poll};
    nic_progress(NETD_NIC_STEP_LINK_ATTACH, "publish NIC to netd link layer");
    error = netd_link_attach(&link_info, &ops, current);
    if (!error) {
        int published = netd_link_namespace_publish(status_config->filed_endpoint_fd,
            nic.package.device.native_device, &link_info, nic.package.wireless);
        if (published) fprintf(stderr, "[netd] net0 sysfs publication failed status=%d\n", published);
        printf("[netd] nic ready generation=%llu mtu=%u carrier=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
            (unsigned long long)generation, info.mtu, info.carrier,
            info.mac[0], info.mac[1], info.mac[2], info.mac[3], info.mac[4], info.mac[5]);
        fflush(stdout);
    }
    return error ? nic_failure(NETD_NIC_STEP_LINK_ATTACH, error, error, 0, 0) : 0;
}

static int restart_generation(void)
{
    struct nic_generation *current = &nic.generation;
    const uint64_t generation = current->id;
    netd_link_namespace_remove(status_config->filed_endpoint_fd);
    (void)netd_link_detach(generation);
    kb2_status_t observed = gpud_process_observe(&current->watch, generation);
    if (observed == KB2_STATUS_ACTION_PENDING) {
        if (kb2_controller_report_fault(nic.controller, generation,
                KB2_FAULT_PROTOCOL, EPIPE) != KB2_STATUS_OK) return -EIO;
    } else if (observed != KB2_STATUS_OK) return -EIO;
    if (kb2_controller_restart(nic.controller) != KB2_STATUS_OK) return -EIO;
    for (;;) {
        const kb2_action_t *action = kb2_controller_pending_action(nic.controller);
        if (!action) return -EIO;
        const kb2_action_type_t type = kb2_action_type(action);
        if (type == KB2_ACTION_ALLOCATE_RESOURCES)
            return kb2_controller_generation(nic.controller) == generation + 1 ? 0 : -EIO;
        if (type == KB2_ACTION_TERMINATE_SANDBOX || type == KB2_ACTION_REAP_SANDBOX) {
            kb2_status_t status = gpud_process_action(&current->watch,
                generation, kb2_action_token(action), 9);
            if (status == KB2_STATUS_ACTION_PENDING) {
                int error = wait_process(current->launch.process.fd);
                if (error) return error;
                continue;
            }
            if (status != KB2_STATUS_OK) return -EIO;
            if (type == KB2_ACTION_REAP_SANDBOX) {
                int error = gpud_native_launch_discard(&current->launch, generation);
                if (!error) error = gpud_lifecycle_release(&current->lifecycle);
                if (!error) error = netd_kobox2_frame_close(&current->frames);
                if (!error) error = ph_ipc_destroy(&current->ipc, generation);
                if (error) return error;
            }
            continue;
        }
        if (type == KB2_ACTION_REVOKE_RESOURCES) {
            int error = pacha_capsule_dma_set_enabled(nic.package.device_fd, 0);
            if (error || complete_action(nic.controller, type, 0, 0))
                return error ? error : -EIO;
            continue;
        }
        if (type == KB2_ACTION_RELEASE_RESOURCES) {
            int error = netd_kobox2_package_unbind(&nic.package, generation);
            if (error || complete_action(nic.controller, type, 0, 0))
                return error ? error : -EIO;
            continue;
        }
        return -EOPNOTSUPP;
    }
}

static void nic_poll(void *context)
{
    (void)context;
    if (!nic.started || nic.failed) return;
    struct nic_generation *current = &nic.generation;
    struct pacha_pollfd probes[2] = {
        {.fd = current->frames.rx_wake_fd, .events = PACHA_FD_EVENT_READABLE},
        {.fd = current->launch.process.fd,
            .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
    };
    const int polled = pacha_fd_poll(probes, 2) > 0;
    const int rx_ready = polled && (probes[0].revents & PACHA_FD_EVENT_READABLE);
    if (rx_ready) {
        uint64_t edges;
        (void)pacha_fd_read(probes[0].fd, &edges, sizeof(edges));
    }
    if (polled && probes[1].revents) {
        int error = restart_generation();
        if (!error) error = start_generation();
        if (error) {
            nic.failed = 1;
            fprintf(stderr, "[netd] nic restart failed status=%d\n", error);
        }
        return;
    }
    /* Socket RPCs also pump this callback. Idle NIC INFO/READ IPC on every
     * such call adds work unrelated to the socket request. RX notifications
     * and full-batch continuation still run immediately; the existing 10 ms
     * main-loop timer bounds quiet link checks and the fallback RX probe.
     * A failed/backwards clock must never suppress a probe. */
    struct timespec now;
    uint64_t now_ns = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec >= 0 &&
        now.tv_nsec >= 0 && now.tv_nsec < 1000000000L &&
        (uint64_t)now.tv_sec <= (UINT64_MAX - (uint64_t)now.tv_nsec) / 1000000000u)
        now_ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
    if (!NETD_NET_RX_CONTROL && !rx_ready && !nic.more_rx &&
        now_ns && current->last_probe_ns && now_ns >= current->last_probe_ns &&
        now_ns - current->last_probe_ns < UINT64_C(10000000))
        return;
    current->last_probe_ns = now_ns;
    nic.more_rx = 0;
    struct kobox_linux_net_info info = {0};
    int error = netd_kobox2_frame_info(&current->frames, &current->ipc,
        current->launch.process.fd, &info);
    if (error) {
        (void)netd_link_set_carrier(current->id, 0);
        return;
    }
    if (memcmp(nic.initial_mac, info.mac, sizeof(nic.initial_mac)) ||
        nic.initial_mtu != info.mtu) {
        (void)netd_link_set_carrier(current->id, 0);
        nic.failed = 1;
        fprintf(stderr, "[netd] NIC identity changed within generation\n");
        return;
    }
    if (nic.package.wireless && current->association_sequence != info.association_sequence) {
        current->association_sequence = info.association_sequence;
        netd_wifi_control_link_changed(info.carrier);
    }
    (void)netd_link_set_carrier(current->id, info.carrier);
    nic.rx_stats = current->frames.shared->rx_stats;
    nic.rx_drops = info.rx_drops;
    for (unsigned round = 0; round < 4; ++round) {
        const struct kobox_linux_net_frame *frames = NULL;
        size_t count = 0;
        error = netd_kobox2_frame_read(&current->frames, &current->ipc,
            current->launch.process.fd, &frames, &count);
        if (error) break;
        for (size_t i = 0; i < count; ++i)
            (void)netd_link_receive(current->id, frames[i].bytes, frames[i].length);
        if (count < PH_NET_FRAME_BATCH) break;
        /* A full final batch can leave the authoritative queue nonempty.
         * Continue on the next event-loop turn instead of waiting for an
         * empty->nonempty edge that cannot happen until we drain it. */
        if (!NETD_NET_RX_CONTROL && round == 3) nic.more_rx = 1;
    }
}

int netd_kobox2_nic_collect_wait_sources(struct pacha_service_wait_set *set)
{
    if (NETD_NET_RX_CONTROL || !nic.started || nic.failed) return 0;
    return pacha_service_wait_add(set, nic.generation.frames.rx_wake_fd,
        PACHA_FD_EVENT_READABLE);
}

int netd_kobox2_nic_rx_pending(void) { return nic.more_rx; }
const struct kobox_linux_net_rx_stats *netd_kobox2_nic_rx_stats(void)
{ return &nic.rx_stats; }
uint64_t netd_kobox2_nic_rx_drops(void) { return nic.rx_drops; }

uint64_t netd_kobox2_wifi_generation(void)
{
    return nic.started && !nic.failed && nic.package.wireless ? nic.generation.id : 0;
}

int netd_kobox2_wifi_command(const void *command, size_t length,
    void *reply, size_t capacity, size_t *received)
{
    if (!netd_kobox2_wifi_generation()) return -EOPNOTSUPP;
    struct nic_generation *current = &nic.generation;
    return netd_kobox2_wifi_request(&current->frames, &current->ipc,
        current->launch.process.fd, command, length, reply, capacity, received);
}

int netd_kobox2_wifi_wiphy(enum netd_wiphy_operation operation, void *reply,
    size_t capacity, size_t *received)
{
    const char *command;
    switch (operation) {
    case NETD_WIPHY_START: command = KOBOX_WIFI_WIPHY_START; break;
    case NETD_INTERFACE_START: command = KOBOX_WIFI_INTERFACE_START; break;
    case NETD_WIPHY_NEXT: command = KOBOX_WIFI_WIPHY_NEXT; break;
    case NETD_WIPHY_CLOSE: command = KOBOX_WIFI_WIPHY_CLOSE; break;
    default: return -EINVAL;
    }
    return netd_kobox2_wifi_command(command, strlen(command), reply, capacity, received);
}

int netd_kobox2_wifi_family(void *reply, size_t capacity, size_t *received)
{
    if (!netd_kobox2_wifi_generation()) return -ENOENT;
    return netd_kobox2_wifi_command(KOBOX_WIFI_NL80211_FAMILY,
        sizeof(KOBOX_WIFI_NL80211_FAMILY) - 1, reply, capacity, received);
}

int netd_kobox2_wifi_configuration(const void *configuration, size_t length)
{
    if (!netd_kobox2_wifi_generation()) return -EOPNOTSUPP;
    struct nic_generation *current = &nic.generation;
    return netd_kobox2_wifi_configure(&current->frames, &current->ipc,
        current->launch.process.fd, configuration, length);
}

int netd_kobox2_wifi_take_events(uint32_t *events)
{
    if (!netd_kobox2_wifi_generation()) return -EOPNOTSUPP;
    struct nic_generation *current = &nic.generation;
    return netd_kobox2_wifi_events(&current->frames, &current->ipc,
        current->launch.process.fd, events);
}

int netd_kobox2_nic_start(struct netd_runtime *runtime)
{
    if (!runtime || !runtime->cfg || nic.started) return -EINVAL;
    status_config = runtime->cfg;
    diagnostic = (struct netd_nic_diagnostic){0};
    nic_progress(NETD_NIC_STEP_PACKAGE, "validate PCI capsule and load Kobox2 package");
    int error = netd_kobox2_package_open(&nic.package,
        (pacha_fd_t)runtime->cfg->filed_endpoint_fd, (pacha_fd_t)runtime->cfg->device_fd);
    if (error) return nic_failure(NETD_NIC_STEP_PACKAGE, error, error, 0, 0);
    nic_progress(NETD_NIC_STEP_CONTROLLER, "create and configure Kobox2 controller");
    kb2_status_t status = kb2_controller_create(controller_allocate,
        controller_deallocate, NULL, &nic.controller);
    if (status != KB2_STATUS_OK)
        return nic_failure(NETD_NIC_STEP_CONTROLLER, -EIO, (int)status, 0, 0);
    error = netd_kobox2_package_configure_controller(&nic.package, nic.controller);
    if (error)
        return nic_failure(NETD_NIC_STEP_CONTROLLER, error, error, 0, 0);
    nic_progress(NETD_NIC_STEP_CONTROLLER, "start Kobox2 controller");
    status = kb2_controller_start(nic.controller);
    if (status != KB2_STATUS_OK)
        return nic_failure(NETD_NIC_STEP_CONTROLLER, -EIO, (int)status, 0, 0);
    error = start_generation();
    if (error) return error;
    nic.started = 1;
    /* Polling is owned by netd's event loop and timer, never by a second
     * thread touching libuinet or the Kobox2 management channel. */
    return 0;
}
