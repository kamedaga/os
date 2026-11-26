/* SPDX-License-Identifier: MIT */
#include "boot_config.h"
#include "supply_namespace.h"
#include "../gpud/include/gpud/boot_config.h"
#include "../usbd/package.h"
#include "../usbd/source_client.h"
#include "../kobox2_owner/boot.h"
#include "evaluator/discovery.h"
#include "../kobox2_adapter/gpio_mmio.h"
#include <pacha/acpi_pci.h>
#include <pacha/bootstrap.h>
#include <pacha/capsule.h>
#include <pacha/ipc.h>
#include <pacha/log.h>
#include <pacha/syscall.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static void *controller_allocate(void *context, size_t size) {
    (void)context;
    return malloc(size);
}

static void controller_deallocate(void *context, void *pointer, size_t size) {
    (void)context;
    (void)size;
    free(pointer);
}

static int complete_action(kb2_controller_t *controller,
    kb2_action_type_t type, uint64_t resource, uint64_t sandbox) {
    const kb2_action_t *action = kb2_controller_pending_action(controller);
    if (!action || kb2_action_type(action) != type)
        return -EINVAL;
    return kb2_controller_complete_action(controller, kb2_action_generation(action),
        kb2_action_token(action), KB2_STATUS_OK, resource, sandbox) == KB2_STATUS_OK ? 0 : -EIO;
}

struct register_provenance {
    struct power_extent region, reservation;
    uint8_t mask, value, shadow_valid, shadow_value, absent_pci_id;
};

struct discovery_context {
    struct power_video_state video;
    unsigned missing_video_reads;
    int refreshing_video;
    struct ph_gpio_view gpio;
    pacha_fd_t device, log_fd, touchpad_fd;
    const struct powerd_i2c_candidate *i2c;
    const struct pacha_acpi_pci_record *pci;
    size_t pci_count;
    struct ph_power_register *registers;
    struct register_provenance *sources;
    size_t count;
};

static void namespace_diagnostic(void *arg, const char *message) {
    struct discovery_context *ctx = arg;
    if (ctx->log_fd >= 16)
        (void)pacha_log_emit(ctx->log_fd, PACHA_LOG_SOURCE_KOBOX2_POWER, message, strlen(message));
}

static int read_pci(void *arg, unsigned segment, unsigned bus, unsigned device,
                    unsigned function, unsigned offset, unsigned bits, uint64_t *value) {
    struct discovery_context *ctx = arg;
    return pacha_acpi_pci_read(ctx->pci, ctx->pci_count, segment, bus, device, function,
                               offset, bits, value);
}

static int record_access(struct discovery_context *ctx, struct register_provenance source,
                           uint64_t address, size_t bytes) {
    for (size_t i = 0; i < ctx->count; ++i)
        if (ctx->registers[i].address == address && ctx->registers[i].bytes == bytes &&
            ctx->sources[i].absent_pci_id == source.absent_pci_id &&
            ctx->sources[i].reservation.bytes == source.reservation.bytes &&
            ctx->sources[i].mask == source.mask && ctx->sources[i].value == source.value) return 0;
    if (ctx->count >= SIZE_MAX / sizeof(*ctx->sources) - 1) return -EOVERFLOW;
    struct ph_power_register *regs = realloc(ctx->registers, (ctx->count + 1) * sizeof(*regs));
    if (!regs) return -ENOMEM;
    ctx->registers = regs;
    struct register_provenance *sources = realloc(ctx->sources, (ctx->count + 1) * sizeof(*sources));
    if (!sources) return -ENOMEM;
    ctx->sources = sources;
    regs[ctx->count] = (struct ph_power_register){address, bytes, source.mask, source.value};
    sources[ctx->count++] = source;
    return 0;
}

static int read_slot(const struct discovery_context *, size_t, uint64_t, uint64_t, uint64_t *);

static int read_nvs(void *arg, struct power_extent region, uint64_t address, unsigned bits, uint64_t *value) {
    struct discovery_context *ctx = arg;
    for (size_t i = 0; i < ctx->count; i++) {
        struct register_provenance s = ctx->sources[i];
        if (s.reservation.bytes && s.region.address == region.address && s.region.bytes == region.bytes &&
            !s.mask && address >= ctx->registers[i].address)
            return read_slot(ctx, i, address - ctx->registers[i].address, bits / 8, value);
    }
    struct pacha_acpi_nvs_read read = {.region = region.address, .length = region.bytes,
        .address = address, .width = bits / 8};
    long status = pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, ctx->device, PACHA_IOCTL_ACPI_NVS_READ, (uintptr_t)&read);
    if (status) {
        char message[128];
        snprintf(message, sizeof(message), "NVS read denied at %#llx/%u region %#llx+%#llx status=%ld",
            (unsigned long long)address, bits, (unsigned long long)region.address,
            (unsigned long long)region.bytes, status);
        namespace_diagnostic(ctx, message);
        return -EACCES;
    }
    *value = read.value;
    if (ctx->refreshing_video) return 0;
    return record_access(ctx, (struct register_provenance){.region = region}, address, bits / 8);
}

static int read_hid_mmio(void *arg, struct power_extent region, struct power_extent reservation,
                         uint64_t address, unsigned bits, uint64_t *value)
{
    struct discovery_context *ctx = arg;
    if (ctx->gpio.resources.count) {
        volatile void *reg = ph_gpio_register(&ctx->gpio, address, bits);
        if (!reg) return -EACCES;
        *value = ph_gpio_load(reg, bits);
        return 0;
    }
    struct pacha_acpi_mmio_access req = {.region = region.address, .length = region.bytes,
        .reservation = reservation.address, .reserved_length = reservation.bytes,
        .address = address, .width = bits / 8};
    if (pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, ctx->device, PACHA_IOCTL_ACPI_MMIO_READ, (uintptr_t)&req))
        return -EACCES;
    *value = req.value;
    /* Read-only provenance: permitting a pad config read cannot authorize
     * a store to any bit of this pad or another pin in its community. */
    reservation.writable = 0;
    return record_access(ctx, (struct register_provenance){.region = region, .reservation = reservation},
                         address, bits / 8);
}

static int record_absent_pci_id(void *arg, uint64_t address, unsigned bits) {
    return record_access(arg, (struct register_provenance){.absent_pci_id = 1}, address, bits / 8);
}

static int admit_region(void *arg, struct power_extent region, struct power_extent reservation) {
    printf("[powerd] EC firmware resource base=%#llx bytes=%llu\n",
           (unsigned long long)region.address, (unsigned long long)region.bytes);
    return record_access(arg, (struct register_provenance){.region = region, .reservation = reservation}, region.address, region.bytes);
}

static int permit_store(void *arg, struct power_extent region, uint64_t address, uint8_t mask, uint8_t value, int private_only) {
    struct discovery_context *ctx = arg;
    if (!mask || (value & ~mask) || address < region.address || address - region.address >= region.bytes)
        return -EINVAL;
    struct register_provenance source = {.region = region, .mask = mask, .value = value};
    for (size_t i = 0; i < ctx->count; ++i) {
        struct register_provenance s = ctx->sources[i];
        if (!s.reservation.bytes || s.region.address != region.address || s.region.bytes != region.bytes)
            continue;
        if (private_only || !s.reservation.writable) return -EACCES;
        source.reservation = s.reservation;
        break;
    }
    if (!source.reservation.bytes) {
        /* AML's byte-sized NVS bookkeeping belongs to this Linux instance.
         * Require actual NVS provenance, keep the assigned value private. */
        uint64_t original;
        if (mask != 255 || read_nvs(ctx, region, address, 8, &original)) return -EACCES;
    }
    /* A private byte used for a firmware boolean can reflect both power
     * states while the device is running. Both values stay in this owner. */
    if (private_only && !source.reservation.bytes && value <= 1) {
        struct register_provenance other = source;
        other.value = !value;
        int status = record_access(ctx, other, address, 1);
        if (status) return status;
    }
    return record_access(ctx, source, address, 1);
}

static void match_i2c_controller(void *arg, unsigned segment, unsigned bus, unsigned devfn)
{
    struct discovery_context *ctx = arg;
    for (size_t i = 0; i < POWERD_I2C_CANDIDATES; ++i) {
        const struct powerd_i2c_candidate *c = &ctx->i2c[i];
        if (c->fd < 16 || c->segment != segment || c->bus != bus || c->devfn != devfn) continue;
        if (!ctx->touchpad_fd || ctx->touchpad_fd == c->fd) ctx->touchpad_fd = c->fd;
        else ctx->touchpad_fd = -1; /* Multiple controllers require separate input sources. */
    }
}

static int discover_resources(const struct powerd_boot_config *config, struct discovery_context *ctx, int video_only) {
    if (config->tables_bytes > SIZE_MAX - 4095 || config->pci_bytes > SIZE_MAX - 4095 ||
        config->pci_bytes % sizeof(struct pacha_acpi_pci_record)) return -EINVAL;
    size_t tables_size = (config->tables_bytes + 4095) & ~(size_t)4095;
    size_t pci_size = (config->pci_bytes + 4095) & ~(size_t)4095;
    void *snapshot = pacha_mmap(config->tables_fd, tables_size, PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
    if (!snapshot) return -ENOMEM;
    void *pci = pacha_mmap(config->pci_fd, pci_size, PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
    int status = -ENOMEM;
    if (pci) {
        if (!video_only) *ctx = (struct discovery_context) {.device = config->device_fd, .log_fd = config->log_fd, .pci = pci,
            .pci_count = config->pci_bytes / sizeof(struct pacha_acpi_pci_record), .i2c = config->i2c};
        struct power_discovery ops = {.context = ctx, .diagnostic = namespace_diagnostic, .read_nvs = read_nvs,
            .read_pci = read_pci, .read_mmio = read_hid_mmio, .i2c_hid = match_i2c_controller, .absent_pci_id = record_absent_pci_id, .permit_store = permit_store, .found = admit_region};
        ctx->pci = pci;
        ctx->pci_count = config->pci_bytes / sizeof(struct pacha_acpi_pci_record);
        struct power_video_state video = {0};
        if (video_only) {
            ctx->refreshing_video = 1;
            ops.video_state = &video;
            ops.absent_pci_id = NULL;
        }
        status = !video_only && config->gpio_fd ? ph_gpio_open(&ctx->gpio, config->gpio_fd, 0) : 0;
        if (!status) status = power_discover(snapshot, config->tables_bytes, &ops);
        if (video_only) {
            ctx->refreshing_video = 0;
            if (!status) {
                free(ctx->video.bytes);
                ctx->video = video;
            }
        } else ph_gpio_release(&ctx->gpio);
        ctx->pci = NULL;
        ctx->pci_count = 0;
        (void)pacha_munmap(pci, pci_size);
    }
    (void)pacha_munmap(snapshot, tables_size);
    return status;
}

static int read_slot(const struct discovery_context *ctx, size_t i, uint64_t offset,
                     uint64_t width, uint64_t *value) {
    struct ph_power_register reg = ctx->registers[i];
    if ((width != 1 && width != 2 && width != 4 && width != 8) ||
        width > reg.bytes || offset > reg.bytes - width) return -EACCES;
    struct register_provenance src = ctx->sources[i];
    if (src.absent_pci_id) {
        if (offset || width != reg.bytes) return -EACCES;
        *value = UINT64_MAX >> (64 - width * 8);
        return 0;
    }
    if (src.reservation.bytes) {
        struct pacha_acpi_mmio_access req = {.region = src.region.address, .length = src.region.bytes,
            .reservation = src.reservation.address, .reserved_length = src.reservation.bytes,
            .address = reg.address + offset, .width = width};
        if (pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, ctx->device, PACHA_IOCTL_ACPI_MMIO_READ, (uintptr_t)&req))
            return -EACCES;
        *value = req.value;
    } else {
        if (offset || width != reg.bytes) return -EACCES;
        struct pacha_acpi_nvs_read req = {.region = src.region.address, .length = src.region.bytes,
            .address = reg.address, .width = width};
        if (pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, ctx->device, PACHA_IOCTL_ACPI_NVS_READ, (uintptr_t)&req))
            return -EACCES;
        *value = req.value;
        uint64_t base = reg.address + offset;
        for (size_t j = 0; j < ctx->count; ++j) {
            uint64_t address = ctx->registers[j].address;
            if (!ctx->sources[j].shadow_valid || address < base || address - base >= width) continue;
            unsigned shift = 8 * (address - base);
            *value = (*value & ~(UINT64_C(255) << shift)) |
                ((uint64_t)ctx->sources[j].shadow_value << shift);
        }
        for (size_t j = 0; j < ctx->video.count; ++j) {
            struct power_video_byte byte = ctx->video.bytes[j];
            if (byte.address < base || byte.address - base >= width) continue;
            unsigned shift = 8 * (byte.address - base);
            *value = (*value & ~(UINT64_C(255) << shift)) | ((uint64_t)byte.value << shift);
        }
    }
    return 0;
}

static int apply_store(struct discovery_context *ctx, size_t i, uint64_t offset, uint64_t byte) {
    struct register_provenance *s = &ctx->sources[i];
    const struct ph_power_register *r = &ctx->registers[i];
    if (offset || r->bytes != 1 || byte > 255 || !s->mask || (byte & s->mask) != s->value)
        return -EACCES;
    if (!s->reservation.bytes) {
        /* Use one current value for every admitted store to this byte. */
        for (size_t j = 0; j < ctx->count; ++j)
            if (ctx->registers[j].address == r->address)
                ctx->sources[j].shadow_valid = 0;
        s->shadow_value = byte;
        s->shadow_valid = 1;
        return 0;
    }
    if (!s->reservation.writable) return -EACCES;
    struct pacha_acpi_mmio_access req = {.region = s->region.address, .length = s->region.bytes,
        .reservation = s->reservation.address, .reserved_length = s->reservation.bytes,
        .address = r->address, .width = 1, .mask = s->mask, .value = s->value};
    return pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, ctx->device, PACHA_IOCTL_ACPI_MMIO_WRITE, (uintptr_t)&req)
        ? -EACCES : 0;
}

static int store_private_word(struct discovery_context *ctx, size_t first, size_t bytes, uint64_t word)
{
    if (bytes != 2 && bytes != 4 && bytes != 8) return -EINVAL;
    uint64_t base = ctx->registers[first].address;
    if (base > UINT64_MAX - bytes) return -EINVAL;
    size_t selected[8];
    for (size_t byte = 0; byte < bytes; ++byte) {
        size_t i = 0;
        for (; i < ctx->count; ++i) {
            if (ctx->registers[i].address == base + byte && ctx->registers[i].bytes == 1 &&
                !ctx->sources[i].reservation.bytes && ctx->sources[i].mask == 255 &&
                ctx->sources[i].value == (uint8_t)(word >> (byte * 8))) break;
        }
        if (i == ctx->count) return -EACCES;
        selected[byte] = i;
    }
    /* All bytes have private NVS backing. Commit together in this single
     * register-server dispatch after checking the entire field. */
    for (size_t byte = 0; byte < bytes; ++byte)
        (void)apply_store(ctx, selected[byte], 0, (uint8_t)(word >> (byte * 8)));
    return 0;
}

static int read_video_shadow(const struct power_video_state *video, uint64_t address,
                             uint64_t width, uint64_t *value) {
    if ((width != 1 && width != 2 && width != 4 && width != 8) ||
        address > UINT64_MAX - (width - 1)) return -EINVAL;
    uint64_t word = 0;
    for (unsigned i = 0; i < width; ++i) {
        size_t j = 0;
        while (j < video->count && video->bytes[j].address != address + i) ++j;
        if (j == video->count) return -EACCES;
        word |= (uint64_t)video->bytes[j].value << (8 * i);
    }
    *value = word;
    return 0;
}

/* An index selects either a scalar exercised by ACPICA at boot or a matched
 * EC resource. No address or firmware reservation is accepted from a client. */
static int serve_register(struct discovery_context *ctx, pacha_fd_t fd, const struct powerd_boot_config *config) {
    struct pacha_ipc_fd grant;
    struct pacha_ipc_msg msg = {.fds = &grant, .fd_capacity = 1}, reply = {.word0 = EACCES};
    int status = pacha_ipc_recv(fd, &msg);
    if (status) return status;
    if (msg.fd_count == 1) {
        if (msg.word3 == PH_POWER_SUPPLY_PUBLISH)
            reply.word0 = power_publish_supply(config->filed_fd, config->netd_fd, grant.fd, msg.word0);
        pacha_fd_close(grant.fd);
    }
    if (!msg.fd_count && msg.word3 == PH_POWER_QUERY_STORE && msg.word2 <= UINT8_MAX) {
        for (size_t i = 0; i < ctx->count; ++i) {
            if (ctx->registers[i].address == msg.word0 && ctx->sources[i].reservation.writable &&
                ctx->sources[i].mask && !apply_store(ctx, i, 0, msg.word2)) {
                reply.word0 = 0;
                break;
            }
        }
    }
    if (!msg.fd_count && msg.word3 == PH_POWER_VIDEO_SHADOW_READ) {
        if (!read_video_shadow(&ctx->video, msg.word0, msg.word2, &reply.word1)) {
            reply.word0 = 0;
        } else if (ctx->video.count && ctx->missing_video_reads < 8) {
            ++ctx->missing_video_reads;
            char message[96];
            snprintf(message, sizeof(message), "unavailable AML register %#llx/%llu",
                (unsigned long long)msg.word0, (unsigned long long)msg.word2);
            namespace_diagnostic(ctx, message);
        }
    }
    if (!msg.fd_count && msg.word0 < ctx->count && !msg.word3 &&
        !read_slot(ctx, msg.word0, msg.word1, msg.word2, &reply.word1)) reply.word0 = 0;
    if (!msg.fd_count && msg.word0 < ctx->count && msg.word3 == 1 &&
        !apply_store(ctx, msg.word0, msg.word1, msg.word2)) reply.word0 = 0;
    if (!msg.fd_count && msg.word0 < ctx->count && msg.word3 == PH_POWER_PRIVATE_STORE &&
        !store_private_word(ctx, msg.word0, msg.word1, msg.word2)) reply.word0 = 0;
    return pacha_ipc_reply(PACHA_IPC_REPLY_IMPLICIT, &reply);
}

static void power_log(const struct powerd_boot_config *config, const char *message) {
    if (config->log_fd < 16) return;
    const size_t length = strlen(message);
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        if (!pacha_log_emit(config->log_fd, PACHA_LOG_SOURCE_KOBOX2_POWER, message, length)) return;
        (void)pacha_syscall0(PACHA_RUNTIME_SYSCALL_YIELD);
    }
}

struct power_register_dispatch {
    struct discovery_context *ctx;
    const struct powerd_boot_config *config;
    pacha_fd_t fd;
};

static int dispatch_register(void *context)
{
    struct power_register_dispatch *d = context;
    return serve_register(d->ctx, d->fd, d->config);
}

static int run(const struct powerd_boot_config *config) {
    power_log(config, "powerd: evaluating firmware namespace");
    struct discovery_context ctx = {0};
    int error = discover_resources(config, &ctx, 0);
    if (error) return error;
    power_log(config, "powerd: namespace ready, opening ACPI package");
    static struct usbd_package package;
    unsigned resource_count = 1;
    if (ctx.touchpad_fd >= 16) {
        struct pacha_capsule_bar_info aperture = {0};
        int bar_status = pacha_capsule_pci_bar_info(ctx.touchpad_fd, 0, &aperture);
        if (!bar_status && aperture.start && aperture.size && (aperture.flags & PACHA_CAPSULE_BAR_MEM)) {
            resource_count = 2;
            char message[120];
            snprintf(message, sizeof(message), "I2C controller BAR0 assigned base=%#llx size=%#llx",
                (unsigned long long)aperture.start, (unsigned long long)aperture.size);
            power_log(config, message);
        }
        else {
            uint32_t command = 0;
            int config_status = pacha_capsule_pci_config_read(ctx.touchpad_fd, 4, 2, &command);
            char message[164];
            snprintf(message, sizeof(message), "I2C controller BAR0 unavailable status=%d base=%#llx size=%#llx flags=%#llx command=%#x config_status=%d",
                bar_status, (unsigned long long)aperture.start, (unsigned long long)aperture.size,
                (unsigned long long)aperture.flags, command, config_status);
            power_log(config, message);
        }
    }
    error = resource_count == 2 ?
        usbd_package_open_touchpad(&package, config->filed_fd, config->device_fd, ctx.touchpad_fd) :
        usbd_package_open_power(&package, config->filed_fd, config->device_fd);
    if (error) return error;
    kb2_controller_t *controller = NULL;
    if (kb2_controller_create(controller_allocate, controller_deallocate, NULL, &controller) != KB2_STATUS_OK)
        return -ENOMEM;
    if ((error = usbd_package_configure_controller(&package, controller))) return error;
    if (kb2_controller_start(controller) != KB2_STATUS_OK) return -EIO;
    const uint64_t generation = kb2_controller_generation(controller);
    if ((error = usbd_package_bind(&package, generation))) return error;
    if ((error = complete_action(controller, KB2_ACTION_ALLOCATE_RESOURCES, 1, 0))) return error;
    struct pacha_ipc_channel_pair management = {.a = -1, .b = -1};
    static struct gpud_native_launch launch;
    static struct gpud_process_watch watch;
    static struct gpud_lifecycle lifecycle;
    static struct ph_ipc ipc;
    struct pacha_ipc_channel_pair registers = {.a = -1, .b = -1};
    error = pacha_ipc_channel_create(&registers, PH_IPC_CHANNEL_RIGHTS | PACHA_FD_RIGHT_CALL |
        PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER, 0);
    if (error) return error;
    struct gpud_launch_blob resources = {.address = PH_POWER_REGISTERS_ADDRESS,
        .bytes = ctx.registers, .size = ctx.count * sizeof(*ctx.registers)};
    struct ph_power_sandbox_config policy = {
        .common = {.size = sizeof(policy), .identity = package.identity,
            .artifact_count = package.artifact_count, .resource_count = resource_count,
            .device = package.device, .platform = package.platform, .log_endpoint_fd = config->log_fd >= 16 ? PH_SANDBOX_LOG_FD : 0},
        .has_gpio = resource_count == 2 && config->gpio_fd >= 16, .register_count = ctx.count, .pci_bytes = config->pci_bytes, .snapshot_bytes = config->tables_bytes};
    for (size_t i = 0; i < POWERD_I2C_CANDIDATES && resource_count == 2; ++i) {
        const struct powerd_i2c_candidate *candidate = &config->i2c[i];
        if (candidate->fd == ctx.touchpad_fd) {
            policy.common.pci_topology.segment = candidate->segment;
            policy.common.pci_topology.bus = candidate->bus;
            policy.common.pci_topology.devfn = candidate->devfn;
            break;
        }
    }
    const struct ph_owner_boot_config start = {.controller = controller,
        .launch = &launch, .ipc = &ipc, .management = &management, .watch = &watch,
        .lifecycle = &lifecycle, .resource_set_id = 1, .sandbox_id = 1,
        .sandbox_config = &policy.common, .image = package.sandbox, .image_size = package.sandbox_size,
        .items = package.items, .artifact_count = package.artifact_count, .resource_count = resource_count,
        .gpio_irq = resource_count == 2 && config->gpio_irq, .gpio_fd = resource_count == 2 ? config->gpio_fd : 0, .acpi_register_fd = registers.b, .extra_blob_count = ctx.count ? 1 : 0, .extra_blobs = &resources,
        .acpi_pci_fd = config->pci_fd, .acpi_tables_fd = config->tables_fd, .log_endpoint_fd = config->log_fd};
    struct ph_owner_boot boot = {0};
    power_log(config, "powerd: starting Linux sandbox");
    kb2_status_t status = ph_owner_boot_begin(&boot, &start);
    while ((status == KB2_STATUS_OK || status == KB2_STATUS_ACTION_PENDING) &&
           boot.phase != PH_OWNER_BOOT_COMPLETE)
        status = ph_owner_boot_step(&boot);
    if (status != KB2_STATUS_OK) {
        char message[112];
        snprintf(message, sizeof(message), "sandbox boot failed phase=%u status=%d native=%d",
                 (unsigned)boot.phase, (int)status, boot.native_error);
        power_log(config, message);
        return -EIO;
    }
    (void)pacha_fd_close(registers.b);
    struct power_register_dispatch dispatch = {&ctx, config, registers.a};
    struct usbd_input_bridge input = {.service_fd = registers.a,
        .dispatch = dispatch_register, .dispatch_context = &dispatch};
    struct usbd_source_client source = {0};
    pacha_fd_t display_ready = config->display_ready_fd;
    int ready = 0;
    for (;;) {
        if (!ready) {
            kb2_status_t status = gpud_lifecycle_ready(&lifecycle);
            if (status == KB2_STATUS_OK) {
                power_log(config, "Linux power drivers started");
                printf("[powerd] Linux power drivers started\n");
                fflush(stdout);
                if (resource_count == 2) {
                    const struct kobox_linux_pci_topology *t = &policy.common.pci_topology;
                    error = usbd_input_bridge_open(&input, &ipc, launch.process.fd, generation);
                    if (!error) error = usbd_source_open(&source, config->input_source_fd,
                        package.device.native_device, generation, t->segment, t->bus,
                        t->devfn >> 3, t->devfn & 7);
                    if (!error) error = usbd_source_sync(&source, &input, &ipc, launch.process.fd, 0);
                    if (error) return error;
                }
                ready = 1;
            } else if (status != KB2_STATUS_ACTION_PENDING) {
                char message[160];
                if (lifecycle.failure_fault)
                    snprintf(message, sizeof(message),
                        "Linux fault vector=%x error=%x core_relative=%u ip=%llx address=%llx",
                        lifecycle.failure_vector, lifecycle.failure_error_code,
                        lifecycle.failure_core_relative, (unsigned long long)lifecycle.failure_ip,
                        (unsigned long long)lifecycle.failure_address);
                else
                    snprintf(message, sizeof(message), "Linux driver startup failed status=%d native=%d phase=%u module=%u loaded=%u bound=%u",
                        (int)status, lifecycle.native_error, lifecycle.progress_phase, lifecycle.progress_module_index,
                        lifecycle.failure_loaded, lifecycle.failure_pci_bound);
                power_log(config, message);
                return -EIO;
            }
        }
        struct pacha_pollfd events[4] = {
            {.fd = launch.process.fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
            {.fd = registers.a, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
            {.fd = ipc.fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
        };
        if (ready && resource_count == 2) events[2].fd = input.event_fd;
        size_t event_count = ready && resource_count == 1 ? 2 : 3;
        const size_t display_index = event_count;
        if (display_ready >= 16)
            events[event_count++] = (struct pacha_pollfd){.fd = display_ready,
                .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
        if (pacha_fd_wait_many(events, event_count, PACHA_FD_WAIT_FOREVER) <= 0) return -EIO;
        if (display_index < event_count && events[display_index].revents) {
            struct pacha_ipc_msg msg = {0};
            if ((events[display_index].revents & PACHA_FD_EVENT_READABLE) &&
                !pacha_ipc_recv(display_ready, &msg) && msg.word0 == GPUD_BOOT_READY_MAGIC &&
                !msg.word1 && msg.word2 == 1) {
                int refreshed = discover_resources(config, &ctx, 1);
                power_log(config, refreshed ? "ACPI video refresh failed" : "ACPI video outputs refreshed");
            }
            pacha_fd_close(display_ready);
            display_ready = -1;
            if (display_index == 2) events[2].revents = 0;
        }
        if (!ready && (events[2].revents & PACHA_FD_EVENT_READABLE) &&
            (events[0].revents || (events[2].revents & PACHA_FD_EVENT_HANGUP)))
            continue;
        if (events[0].revents || ((events[1].revents | events[2].revents) & PACHA_FD_EVENT_HANGUP)) {
            char message[144];
            int result = gpud_native_process_poll(&launch.process, generation);
            snprintf(message, sizeof(message), "Linux sandbox events process=%x registers=%x management=%x wait=%d state=%llu code=%llu",
                     (unsigned)events[0].revents, (unsigned)events[1].revents, (unsigned)events[2].revents, result,
                     (unsigned long long)launch.process.exit.state, (unsigned long long)launch.process.exit.code);
            power_log(config, message);
            return -EPIPE;
        }
        if ((events[1].revents & PACHA_FD_EVENT_READABLE) && dispatch_register(&dispatch)) return -EIO;
        if (ready && resource_count == 2 && (events[2].revents & PACHA_FD_EVENT_READABLE)) {
            uint64_t signaled;
            if (pacha_fd_read(input.event_fd, &signaled, sizeof(signaled)) != sizeof(signaled)) return -EIO;
            error = usbd_source_pump(&source, &input, &ipc, launch.process.fd);
            if (error) return error;
        }
    }
}

int main(int argc, char **argv) {
    (void)argc;
    struct powerd_boot_config config;
    pacha_fd_t fd = pacha_bootstrap_fd_from_argv(argv);
    if (fd < 16 || pacha_fd_read(fd, &config, sizeof(config)) != sizeof(config) ||
        config.size != sizeof(config) || config.device_fd < 16 || config.filed_fd < 16 ||
        config.pci_fd < 16 || !config.pci_bytes || config.tables_fd < 16 || !config.tables_bytes)
        return 1;
    int error = run(&config);
    char message[80];
    snprintf(message, sizeof(message), "powerd stopped status=%d", error);
    power_log(&config, message);
    fprintf(stderr, "[powerd] stopped status=%d\n", error);
    return 1;
}
