#define _GNU_SOURCE

#include "bootstrap_abi.h"
#include "pressure_manager.h"
#include "bootfs_reader.h"
#include "filed/live_bootstrap.h"
#include "pacha/capsule.h"
#include <pacha/acpi_pci.h>
#include "../../powerd/evaluator/discovery.h"
#include <stdlib.h>
#include "pacha/ipc.h"
#include "pacha/root_handoff.h"
#include "pacha/live_bootstrap.h"
#include "pacha/syscall.h"
#include "pachaos_capsule_launcher.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const uint64_t channel_rights = PACHA_FD_RIGHT_INSPECT |
    PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL |
    PACHA_FD_RIGHT_SET_FLAGS | PACHA_FD_RIGHT_CLOSE |
    PACHA_FD_RIGHT_SEND | PACHA_FD_RIGHT_RECV |
    PACHA_FD_RIGHT_CALL | PACHA_FD_RIGHT_TRANSFER;


static int is_nvme(const struct pacha_capsule_pci_function *device)
{
    return device->class_code == 0x010802;
}

static int set_inherit(pacha_fd_t fd, int enabled)
{
    return (pacha_fd_t)pacha_fd_fcntl(fd, PACHA_FD_FCNTL_SET_FLAGS,
        enabled ? PACHA_FD_FLAG_INHERIT : 0,
        PACHA_FD_FLAG_INHERIT);
}

static pacha_fd_t create_handoff_vmo(const void *data, size_t bytes)
{
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    if (!bytes || bytes > SIZE_MAX - 4095) return -22;
    size_t extent = (bytes + 4095) & ~(size_t)4095;
    const pacha_fd_t fd = pacha_vmo_create(extent, rights, 0);
    if (fd < 16) return fd;
    void *page = pacha_mmap(fd, extent, PACHA_PROT_READ | PACHA_PROT_WRITE,
        PACHA_MMAP_SHARED, 0);
    if (page == NULL) {
        (void)pacha_fd_close(fd);
        return -5;
    }
    memcpy(page, data, bytes);
    if (pacha_munmap(page, extent)) {
        (void)pacha_fd_close(fd);
        return -5;
    }
    return fd;
}

static int send_handoff_message(pacha_fd_t channel_fd, const struct pacha_ipc_msg *msg)
{
    for (;;) {
        int status = pacha_ipc_send(channel_fd, msg);
        if (status != PACHA_ERR_NOT_READY) return status;
        struct pacha_pollfd wait = {.fd = channel_fd, .events = PACHA_FD_EVENT_WRITABLE};
        if (pacha_fd_wait_many(&wait, 1, PACHA_FD_WAIT_FOREVER) <= 0 ||
            !(wait.revents & PACHA_FD_EVENT_WRITABLE)) return -5;
    }
}

static int send_root_batch(pacha_fd_t channel_fd,
    const struct pacha_root_handoff *handoff, const pacha_fd_t *selected)
{
    const pacha_fd_t metadata_fd = create_handoff_vmo(handoff, sizeof(*handoff));
    if (metadata_fd < 16) return metadata_fd;
    struct pacha_ipc_fd fds[1 + PACHA_ROOT_HANDOFF_BATCH_DEVICES];
    memset(fds, 0, sizeof(fds));
    struct pacha_fd_info info;
    if (pacha_fd_get_info(metadata_fd, &info) != 0) {
        (void)pacha_fd_close(metadata_fd);
        return -13;
    }
    fds[0].fd = (uint64_t)(uint32_t)metadata_fd;
    fds[0].rights = info.rights;
    fds[0].transfer_flags = PACHA_IPC_TRANSFER_MOVE;
    for (uint64_t i = 0; i < handoff->device_count; i++) {
        if (pacha_fd_get_info(selected[i], &info) != 0) {
            (void)pacha_fd_close(metadata_fd);
            return -13;
        }
        fds[i + 1].fd = (uint64_t)(uint32_t)selected[i];
        fds[i + 1].rights = info.rights;
        fds[i + 1].transfer_flags = PACHA_IPC_TRANSFER_MOVE;
    }
    const struct pacha_ipc_msg msg = {
        .word0 = PACHA_ROOT_HANDOFF_MAGIC,
        .word1 = sizeof(*handoff),
        .word2 = handoff->device_count,
        .word3 = handoff->flags,
        .fds = fds,
        .fd_count = handoff->device_count + 1,
    };
    int status = send_handoff_message(channel_fd, &msg);
    if (status != 0) (void)pacha_fd_close(metadata_fd);
    return status;
}

static int send_power_pci(pacha_fd_t channel, const struct pacha_acpi_pci_record *records, size_t count)
{
    size_t bytes = count * sizeof(*records);
    pacha_fd_t fd = create_handoff_vmo(records, bytes);
    if (fd < 16) return fd;
    struct pacha_ipc_fd transfer = {.fd = fd, .rights = PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER,
        .transfer_flags = PACHA_IPC_TRANSFER_MOVE};
    const struct pacha_ipc_msg msg = {.word0 = PACHA_ROOT_ACPI_PCI, .word1 = bytes,
        .fds = &transfer, .fd_count = 1};
    int status = send_handoff_message(channel, &msg);
    if (status) (void)pacha_fd_close(fd);
    return status;
}

static int claim_pci(pacha_fd_t channel_fd, struct pacha_root_handoff *handoff,
    pacha_fd_t *selected, uint64_t index, const struct pacha_capsule_pci_function *device,
    struct pacha_acpi_pci_record *r, const struct power_extent *window)
{
    int status;
    if (handoff->device_count == PACHA_ROOT_HANDOFF_BATCH_DEVICES) {
        status = send_root_batch(channel_fd, handoff, selected);
        if (status != 0) return status;
        handoff->device_count = 0;
        memset(handoff->devices, 0, sizeof(handoff->devices));
    }
    pacha_fd_t fd = window ? pacha_capsule_pci_claim_in_window(index, 0, window->address, window->bytes) : -1;
    if (window && fd < 16)
        fprintf(stderr, "[seed0boot] PCI %02x:%02x.%u BAR0 assignment failed status=%lld\n",
            (unsigned)device->bus, (unsigned)device->device, (unsigned)device->function, (long long)fd);
    /* A failed assignment must not prevent the independent EC device from
     * reaching powerd. Its BAR preflight disables the input path. */
    if (fd < 16) fd = pacha_capsule_pci_claim(index);
    if (fd < 16) return fd;
    const uint64_t slot = handoff->device_count++;
    selected[slot] = fd;
    handoff->devices[slot] = (struct pacha_root_device_record) {
        .transfer_index = slot,
        .resource_id = device->resource_id,
        .vendor_id = device->vendor_id,
        .device_id = device->device_id,
        .subsystem_id = device->subsystem_id,
        .class_code = device->class_code,
        .resource_kind = PACHA_ROOT_DEVICE_PCI,
        .pci_segment = 0,
        .pci_bus = (uint32_t)device->bus,
        .pci_device = (uint32_t)device->device,
        .pci_function = (uint32_t)device->function,
    };
    if (r) {
        /* Host bridge AML uses chipset configuration registers. For other
         * selected devices the standard header covers topology and IDs. */
        size_t limit = device->class_code == 0x060000 ? sizeof(r->config) : 64;
        for (unsigned off = 4; off < limit; off += 4) {
            uint32_t value;
            if (pacha_capsule_pci_config_read(fd, off, 4, &value)) break;
            memcpy(r->config + off, &value, sizeof(value));
            r->length += sizeof(value);
        }
    }
    return 0;
}

struct boot_intx_candidate {
    unsigned devfn, pin;
    uint32_t gsi;
};
struct boot_pci_discovery {
    pacha_fd_t ec;
    const struct pacha_acpi_pci_record *records;
    size_t count;
    struct {
        uint32_t bdf;
        struct power_extent window;
    } roots[4];
    size_t root_count;
    struct boot_intx_candidate routes[16];
    size_t route_count;
    struct power_gpio_resources gpio;
    int gpio_ambiguous;
};

static int boot_pci_read(void *arg, unsigned seg, unsigned bus, unsigned dev, unsigned fn,
    unsigned offset, unsigned bits, uint64_t *value)
{
    struct boot_pci_discovery *ctx = arg;
    return pacha_acpi_pci_read(ctx->records, ctx->count, seg, bus, dev, fn, offset, bits, value);
}

static int boot_nvs_read(void *arg, struct power_extent region, uint64_t address,
    unsigned bits, uint64_t *value)
{
    struct boot_pci_discovery *ctx = arg;
    struct pacha_acpi_nvs_read request = {.region = region.address, .length = region.bytes,
        .address = address, .width = bits / 8};
    int status = pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, ctx->ec, PACHA_IOCTL_ACPI_NVS_READ,
        (uintptr_t)&request);
    if (!status) *value = request.value;
    return status;
}

static void boot_gpio_resources(void *arg, const struct power_gpio_resources *resources)
{
    struct boot_pci_discovery *ctx = arg;
    if (ctx->gpio.count) {
        ctx->gpio_ambiguous = 1;
        return;
    }
    ctx->gpio = *resources;
}

static void boot_pci_intx(void *arg, unsigned segment, unsigned bus, unsigned devfn,
                          unsigned pin, uint32_t gsi)
{
    struct boot_pci_discovery *ctx = arg;
    if (segment || bus || pin < 1 || pin > 4 ||
        ctx->route_count >= sizeof(ctx->routes) / sizeof(ctx->routes[0])) return;
    ctx->routes[ctx->route_count++] = (struct boot_intx_candidate){devfn, pin, gsi};
}

static void boot_pci_window(void *arg, unsigned seg, unsigned bus, unsigned devfn,
    struct power_extent window)
{
    struct boot_pci_discovery *ctx = arg;
    /* Restrict the first allocator to root-bus 64-bit MMIO above the x86
     * low DMA aperture. Firmware supplies both extent and device identity. */
    if (seg || bus || !window.writable || window.address < (UINT64_C(1) << 32) ||
        window.bytes < 4096 || window.address > UINT64_MAX - window.bytes) return;
    for (size_t i = 0; i < ctx->root_count; ++i)
        if (ctx->roots[i].bdf == devfn) {
            if (window.bytes > ctx->roots[i].window.bytes) ctx->roots[i].window = window;
            return;
        }
    if (ctx->root_count == sizeof(ctx->roots) / sizeof(ctx->roots[0])) return;
    ctx->roots[ctx->root_count].bdf = devfn;
    ctx->roots[ctx->root_count++].window = window;
}

static int send_root_handoff(pacha_fd_t channel_fd, int live_mode, int installer_mode)
{
    const struct seed0_init_descriptor_page *desc = seed0_bootstrap_descriptor();
    if (channel_fd < 16 || desc == NULL) return -22;
    const long function_count = pacha_capsule_pci_function_count();
    if (function_count < 0) return (int)function_count;

    struct pacha_root_handoff handoff;
    memset(&handoff, 0, sizeof(handoff));
    handoff.magic = PACHA_ROOT_HANDOFF_MAGIC;
    handoff.size = sizeof(handoff);
    pacha_fd_t selected[PACHA_ROOT_HANDOFF_BATCH_DEVICES];
    struct pacha_acpi_pci_record *catalog = NULL;
    if (desc->acpi_tables_fd && function_count > 0) {
        if ((size_t)function_count > SIZE_MAX / sizeof(*catalog)) return -22;
        catalog = calloc(function_count, sizeof(*catalog));
        if (!catalog) return -12;
    }
    uint64_t pending[4];
    size_t pending_count = 0;
    struct boot_pci_discovery discovery = {.records = catalog, .count = function_count};
    int status = 0;
    for (uint64_t index = 0; index < (uint64_t)function_count; index++) {
        struct pacha_capsule_pci_function device;
        status = pacha_capsule_pci_function_at(index, &device);
        if (status != 0) goto fail;
        struct pacha_acpi_pci_record *r = catalog ? &catalog[index] : NULL;
        if (r) {
            r->bdf = (device.bus << 8) | (device.device << 3) | device.function;
            uint32_t id = device.vendor_id | (device.device_id << 16);
            memcpy(r->config, &id, sizeof(id));
            r->length = sizeof(id);
        }
        if (catalog && device.vendor_id == 0x8086 && (device.class_code >> 8) == 0x0c80 &&
            device.device_id >= 0xa0e8 && device.device_id <= 0xa0eb &&
            pending_count < sizeof(pending) / sizeof(pending[0])) {
            pending[pending_count++] = index;
            continue;
        }
        if (live_mode) {
            const int xhci = device.class_code == 0x0c0330;
            /* Tiger Lake-LP Serial IO I2C functions supported by intel-lpss-pci.
             * Hand them to the root owner for ACPI companion matching. */
            const int lpss_i2c = device.vendor_id == 0x8086 &&
                (device.class_code >> 8) == 0x0c80 &&
                device.device_id >= 0xa0e8 && device.device_id <= 0xa0eb;
            const int display = (device.class_code >> 16) == 0x03;
            const int ethernet = (device.class_code >> 8) == 0x0200;
            /* Only the explicit installer image gets an NVMe capability.
             * Ordinary RAM-only live boot cannot probe an untested disk. */
            if (!xhci && !lpss_i2c && !display && !ethernet && !(r && (device.class_code >> 16) == 6) &&
                !(installer_mode && is_nvme(&device))) continue;
        } else if (is_nvme(&device)) continue;
        status = claim_pci(channel_fd, &handoff, selected, index, &device, r, NULL);
        if (status) goto fail;
    }
    long platform_count = pacha_capsule_platform_function_count();
    if (platform_count < 0) { status = (int)platform_count; goto fail; }
    for (uint64_t index = 0; index < (uint64_t)platform_count; index++) {
        struct pacha_capsule_platform_function platform;
        status = pacha_capsule_platform_function_at(index, &platform);
        if (status) goto fail;
        const int keyboard = platform.kind == PACHA_PLATFORM_DEVICE_I8042 &&
            platform.data_port == 0x60 && platform.command_port == 0x64 &&
            platform.irq == 1 && (platform.flags & PACHA_PLATFORM_FADT_8042);
        const int ec = platform.kind == PACHA_PLATFORM_DEVICE_ACPI_EC &&
            platform.data_port && platform.command_port && platform.data_port != platform.command_port &&
            platform.irq && (platform.flags & PACHA_PLATFORM_ECDT);
        if (!keyboard && !ec && platform.kind != PACHA_PLATFORM_DEVICE_GPIO) {
            status = -22; goto fail;
        }
        if (handoff.device_count == PACHA_ROOT_HANDOFF_BATCH_DEVICES) {
            status = send_root_batch(channel_fd, &handoff, selected);
            if (status) goto fail;
            handoff.device_count = 0;
            memset(handoff.devices, 0, sizeof(handoff.devices));
        }
        const pacha_fd_t fd = pacha_capsule_platform_claim(index);
        if (fd < 16) { status = (int)fd; goto fail; }
        if (ec && pending_count && desc->acpi_tables_bytes &&
            desc->acpi_tables_bytes <= SIZE_MAX - 4095) {
            discovery.ec = fd;
            size_t length = (desc->acpi_tables_bytes + 4095) & ~(size_t)4095;
            void *tables = pacha_mmap(desc->acpi_tables_fd, length, PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
            if (tables) {
                struct power_discovery ops = {.context = &discovery, .read_nvs = boot_nvs_read,
                    .read_pci = boot_pci_read, .root_window = boot_pci_window, .pci_intx = boot_pci_intx,
                    .gpio = boot_gpio_resources};
                if (power_discover(tables, desc->acpi_tables_bytes, &ops)) {
                    discovery.root_count = 0;
                    discovery.route_count = 0;
                    discovery.gpio.count = 0;
                }
                if (discovery.gpio.count && !discovery.gpio_ambiguous) {
                    struct pacha_gpio_windows request = {.count = discovery.gpio.count};
                    for (unsigned i = 0; i < request.count; ++i) {
                        request.windows[i].start = discovery.gpio.windows[i].address;
                        request.windows[i].bytes = discovery.gpio.windows[i].bytes;
                    }
                    long reserved = pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, fd,
                        PACHA_IOCTL_ACPI_RESERVE_GPIO, (uintptr_t)&request);
                    if (!reserved && discovery.gpio.irq_audited) {
                        long bound = pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, fd,
                            PACHA_IOCTL_GPIO_BIND_IRQ, discovery.gpio.gsi);
                        printf("[seed0boot] audited GPIO GSI=%u bind=%ld\n", discovery.gpio.gsi, bound);
                    }
                    if (!reserved) platform_count = pacha_capsule_platform_function_count();
                    printf("[seed0boot] HID GPIO reservation=%ld\n", reserved);
                    printf("[seed0boot] HID GPIO parent GSI=%u shared=%u windows=%u\n",
                        discovery.gpio.gsi, discovery.gpio.shared, discovery.gpio.count);
                    for (unsigned i = 0; i < discovery.gpio.count; ++i)
                        printf("[seed0boot] HID GPIO community %u %#llx+%#llx\n", i,
                            (unsigned long long)discovery.gpio.windows[i].address,
                            (unsigned long long)discovery.gpio.windows[i].bytes);
                }
                (void)pacha_munmap(tables, length);
            }
        }
        const uint64_t slot = handoff.device_count++;
        selected[slot] = fd;
        handoff.devices[slot] = (struct pacha_root_device_record){
            .transfer_index = slot, .resource_id = platform.resource_id,
            .resource_kind = PACHA_ROOT_DEVICE_PLATFORM, .platform_kind = platform.kind,
        };
    }
    for (size_t i = 0; i < pending_count; ++i) {
        uint64_t index = pending[i];
        struct pacha_capsule_pci_function device;
        status = pacha_capsule_pci_function_at(index, &device);
        if (status) goto fail;
        const struct power_extent *window = NULL;
        for (size_t w = 0; w < discovery.root_count; ++w) {
            if (discovery.roots[w].bdf != catalog[index].bdf) continue;
            window = &discovery.roots[w].window;
            printf("[seed0boot] I2C BDF=%#x root window=%#llx+%#llx before claim\n",
                catalog[index].bdf, (unsigned long long)discovery.roots[w].window.address,
                (unsigned long long)discovery.roots[w].window.bytes);
        }
        status = claim_pci(channel_fd, &handoff, selected, index, &device, &catalog[index], window);
        if (status) goto fail;
        /* Before claim the target has no config grant. Match the interrupt
         * pin from the newly owned function before handing its FD to root. */
        uint32_t pin;
        pacha_fd_t device_fd = selected[handoff.device_count - 1];
        if (pacha_capsule_pci_config_read(device_fd, 0x3d, 1, &pin)) continue;
        for (size_t j = 0; j < discovery.route_count; ++j) {
            const struct boot_intx_candidate *route = &discovery.routes[j];
            if (route->devfn != catalog[index].bdf || route->pin != pin) continue;
            long bind = pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, device_fd, PACHA_IOCTL_PCI_BIND_INTX,
                (uint64_t)pin << 32 | route->gsi);
            printf("[seed0boot] PCI BDF=%#x INT%c firmware GSI=%u bind=%ld before handoff\n",
                catalog[index].bdf, 'A' + (int)pin - 1, route->gsi, bind);
            break;
        }
    }
    if (desc->acpi_tables_fd) {
        struct pacha_ipc_fd table = {
            .fd = desc->acpi_tables_fd,
            .rights = PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_INSPECT |
                PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER,
            .transfer_flags = PACHA_IPC_TRANSFER_MOVE,
        };
        const struct pacha_ipc_msg msg = {.word0 = PACHA_ROOT_ACPI_TABLES,
            .word1 = desc->acpi_tables_bytes, .fds = &table, .fd_count = 1};
        int error = send_handoff_message(channel_fd, &msg);
        if (error) { status = error; goto fail; }
    }
    if (catalog) {
        status = send_power_pci(channel_fd, catalog, function_count);
        if (status) goto fail;
        free(catalog);
        catalog = NULL;
    }
    handoff.flags = PACHA_ROOT_HANDOFF_FLAG_LAST;
    status = send_root_batch(channel_fd, &handoff, selected);
    if (status == 0) return 0;
fail:
    free(catalog);
    for (uint64_t i = 0; i < handoff.device_count; i++)
        (void)pacha_fd_close(selected[i]);
    return status;
}

static int serve_power_requests(pacha_fd_t power_fd, pacha_fd_t registration_fd)
{
    if (power_fd < 16) return -22;
    /* Both boot paths have handed off an independent archive. Pressure policy
     * is our last reader; keep only its parsed values in this service loop. */
    seed0_pressure_init();
    const struct seed0_init_descriptor_page *desc = seed0_bootstrap_descriptor();
    if (desc && desc->bootfs_archive.size_bytes &&
        desc->bootfs_archive.size_bytes <= SIZE_MAX - 4095) {
        size_t length = (desc->bootfs_archive.size_bytes + 4095) & ~(size_t)4095;
        if (pacha_munmap((void *)(uintptr_t)desc->bootfs_archive.image_va, length))
            fprintf(stderr, "[seed0boot] could not release bootstrap archive mapping\n");
    }
    int power_closed = 0;
    for (;;) {
        struct pacha_ipc_fd reply_fd = {0};
        struct pacha_ipc_msg request;
        memset(&request, 0, sizeof(request));
        request.fds = &reply_fd;
        request.fd_capacity = 1;
        const unsigned interval = seed0_pressure_poll(registration_fd);
        if (power_closed) {
            /* With no power peer, retain manager lifetime and its timer.
             * A dead registration channel must not turn this into a spin. */
            uint64_t delay[2] = {0, (uint64_t)interval * 1000000};
            (void)pacha_syscall1(PACHA_RUNTIME_SYSCALL_NANOSLEEP, (uintptr_t)delay);
            continue;
        }
        const int status = pacha_ipc_recv_wait(power_fd, &request, interval);
        if (status == PACHA_ERR_NOT_READY) continue;
        if (status != 0) {
            fprintf(stderr, "[seed0boot] power channel closed status=%d\n", status);
            power_closed = 1;
            continue;
        }
        if (request.word0 != PACHA_LIVE_SYSTEM_REQUEST_MAGIC ||
            (request.word1 != PACHA_SYSTEM_POWER_OFF &&
             request.word1 != PACHA_SYSTEM_REBOOT &&
             request.word1 != PACHA_SYSTEM_SET_REALTIME) || request.fd_count != 0) {
            fprintf(stderr, "[seed0boot] invalid system request\n");
            if (request.fd_count == 1 && reply_fd.fd >= 16)
                (void)pacha_fd_close((pacha_fd_t)reply_fd.fd);
            const struct pacha_ipc_msg invalid = {.word1 = (uint64_t)(int64_t)-22};
            (void)pacha_ipc_reply(PACHA_IPC_REPLY_IMPLICIT, &invalid);
            continue;
        }
        if (request.word1 == PACHA_SYSTEM_SET_REALTIME) {
            const long result = pacha_syscall3(PACHA_RUNTIME_SYSCALL_SYSTEM_CONTROL,
                request.word1, request.word2, request.word3);
            const struct pacha_ipc_msg response = {
                .word0 = PACHA_LIVE_SYSTEM_REQUEST_MAGIC,
                .word1 = (uint64_t)result,
            };
            (void)pacha_ipc_reply(PACHA_IPC_REPLY_IMPLICIT, &response);
            continue;
        }
        printf("[seed0boot] ACPI %s requested\n",
            request.word1 == PACHA_SYSTEM_POWER_OFF ? "poweroff" : "reboot");
        fflush(stdout);
        const long result = pacha_syscall1(PACHA_RUNTIME_SYSCALL_SYSTEM_CONTROL,
            request.word1);
        if (!result) { seed0_pressure_shutdown(); return 0; }
        fprintf(stderr, "[seed0boot] ACPI %s failed status=%ld\n",
            request.word1 == PACHA_SYSTEM_POWER_OFF ? "poweroff" : "reboot", result);
        const struct pacha_ipc_msg response = {
            .word0 = PACHA_LIVE_SYSTEM_REQUEST_MAGIC,
            .word1 = (uint64_t)result,
        };
        (void)pacha_ipc_reply(PACHA_IPC_REPLY_IMPLICIT, &response);
    }
}

static int launch_live_root(void)
{
    const unsigned char *installer_marker = NULL;
    uint32_t installer_marker_size = 0;
    const int marker_status = seed0_bootfs_open_file(
        "/etc/pacha/installer-mode", &installer_marker, &installer_marker_size);
    static const char expected_marker[] = "installer-v1\n";
    if (marker_status != 0 && marker_status != -5) return 25;
    if (marker_status == 0 &&
        (installer_marker_size != sizeof(expected_marker) - 1 ||
         memcmp(installer_marker, expected_marker, sizeof(expected_marker) - 1)))
        return 25;
    const int installer_mode = marker_status == 0;
    struct pacha_ipc_channel_pair pressure_export = {.a=-1, .b=-1};
    if (pacha_ipc_channel_create(&pressure_export, channel_rights, 0)) return 20;
    struct pacha_ipc_channel_pair ready = { .a = -1, .b = -1 };
    struct pacha_ipc_channel_pair unix_path = { .a = -1, .b = -1 };
    struct pacha_ipc_channel_pair root_handoff = { .a = -1, .b = -1 };
    struct pacha_ipc_channel_pair power = { .a = -1, .b = -1 };
    if (pacha_ipc_channel_create(&ready, channel_rights, 0) != 0 ||
        pacha_ipc_channel_create(&unix_path, channel_rights, 0) != 0 ||
        pacha_ipc_channel_create(&root_handoff, channel_rights, 0) != 0 ||
        pacha_ipc_channel_create(&power, channel_rights, 0) != 0)
        return 20;
    pacha_fd_t endpoint_fd = -1;
    int status = seed0_launch_live_filed(ready.b, unix_path.a, pressure_export.b,
        &endpoint_fd);
    (void)pacha_fd_close(pressure_export.b);
    (void)pacha_fd_close(ready.b);
    (void)pacha_fd_close(unix_path.a);
    if (status != 0) {
        fprintf(stderr, "[seed0boot] live filed launch failed status=%d\n", status);
        (void)pacha_fd_close(ready.a);
        return 21;
    }
    struct pacha_ipc_msg message;
    memset(&message, 0, sizeof(message));
    status = pacha_ipc_recv_wait(ready.a, &message, PACHA_FD_WAIT_FOREVER);
    (void)pacha_fd_close(ready.a);
    if (status != 0 || message.word0 != FILED_LIVE_READY_MAGIC ||
        message.fd_count != 0) {
        fprintf(stderr, "[seed0boot] live root ready failed status=%d magic=0x%llx\n",
            status, (unsigned long long)message.word0);
        (void)pacha_fd_close(endpoint_fd);
        return 22;
    }
    printf("[seed0boot] RAM root ready; launching live services\n");
    fflush(stdout);
    status = seed0_launch_live_seed0root(endpoint_fd, unix_path.b,
        root_handoff.a, power.b, pressure_export.a);
    (void)pacha_fd_close(pressure_export.a);
    (void)pacha_fd_close(endpoint_fd);
    (void)pacha_fd_close(unix_path.b);
    (void)pacha_fd_close(root_handoff.a);
    (void)pacha_fd_close(power.b);
    if (status != 0) {
        fprintf(stderr, "[seed0boot] live services launch failed status=%d\n",
            status);
        (void)pacha_fd_close(root_handoff.b);
        return 23;
    }
    status = send_root_handoff(root_handoff.b, 1, installer_mode);
    if (status != 0) {
        fprintf(stderr, "[seed0boot] live device handoff failed status=%d\n",
            status);
        return 24;
    }
    return serve_power_requests(power.a, root_handoff.b);
}

int main(void)
{
    printf("[seed0boot] start\n");
    const unsigned char *profile = NULL;
    uint32_t profile_size = 0;
    const int profile_status = seed0_bootfs_open_file(
        "/etc/pacha/boot-profile", &profile, &profile_size);
    if (profile_status == 0) {
        static const char wanted[] = "ram-tmpfs-v1\n";
        if (profile_size != sizeof(wanted) - 1u ||
            memcmp(profile, wanted, sizeof(wanted) - 1u) != 0) {
            fprintf(stderr, "[seed0boot] unsupported boot profile\n");
            return 19;
        }
        return launch_live_root();
    }
    if (profile_status != -5) return 18;
    struct pacha_ipc_channel_pair root_ready = { .a = -1, .b = -1 };
    struct pacha_ipc_channel_pair root_handoff = { .a = -1, .b = -1 };
    struct pacha_ipc_channel_pair power = { .a = -1, .b = -1 };
    if (pacha_ipc_channel_create(&root_ready, channel_rights,
            PACHA_FD_FLAG_INHERIT) != 0 ||
        pacha_ipc_channel_create(&root_handoff, channel_rights,
            PACHA_FD_FLAG_INHERIT) != 0 ||
        pacha_ipc_channel_create(&power, channel_rights, 0) != 0)
        return 10;
    if (set_inherit(root_ready.a, 0) != 0 ||
        set_inherit(root_handoff.a, 0) != 0)
        return 10;

    int status = seed0_launch_storage_boot_nvme(
        root_ready.b, root_handoff.b, power.b);
    if (status != 0) {
        fprintf(stderr, "[seed0boot] storage_boot launch failed status=%d\n", status);
        return 11;
    }
    (void)pacha_fd_close(root_ready.b);
    (void)pacha_fd_close(root_handoff.b);
    (void)pacha_fd_close(power.b);

    struct pacha_ipc_msg ready;
    memset(&ready, 0, sizeof(ready));
    status = pacha_ipc_recv_wait(root_ready.a, &ready, PACHA_FD_WAIT_FOREVER);
    (void)pacha_fd_close(root_ready.a);
    if (status != 0 || ready.word0 != PACHA_ROOT_READY_MAGIC ||
        ready.word1 != 0 || ready.fd_count != 0) {
        fprintf(stderr, "[seed0boot] root ready failed status=%d magic=0x%llx fds=%llu\n",
            status, (unsigned long long)ready.word0,
            (unsigned long long)ready.fd_count);
        return 12;
    }
    status = send_root_handoff(root_handoff.a, 0, 0);
    if (status != 0) {
        fprintf(stderr, "[seed0boot] root capability handoff failed status=%d\n", status);
        return 13;
    }
    printf("[seed0boot] root capability handoff complete; authority closed\n");
    fflush(stdout);
    fflush(stderr);

    return serve_power_requests(power.a, root_handoff.a);
}
