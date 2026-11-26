/* SPDX-License-Identifier: MIT */
#include "power_native.h"
#include <pacha/acpi_pci.h>
#include "host.h"
#include "gpio_mmio.h"
#include "platform_grant.h"
#include "sandbox_config.h"
#include <kobox2/acpi_power_layout.h>

static const struct pacha_acpi_pci_record *pci_records;
static size_t pci_count, register_count;
static pacha_fd_t controller = -1;
static struct ph_gpio_view gpio;
struct platform_line {
    struct pacha_capsule_irq irq;
    _Atomic uint64_t delivered;
    unsigned pending_bit;
};
static struct platform_line sci = {.pending_bit = 1}, gpio_irq = {.pending_bit = 2};
static _Atomic unsigned pending_lines;

static unsigned take_pending_lines(void)
{
    return atomic_exchange_explicit(&pending_lines, 0, memory_order_acq_rel);
}

int ph_power_grant_take(struct ph_bootstrap_receiver *bundle, const struct ph_package *package,
    const struct ph_platform_authority *authority)
{
    static const uint8_t schema[32] = KB2_ACPI_POWER_SCHEMA_SHA256_BYTES;
    return ph_platform_grant_take(bundle, package, authority, schema,
        KB2_ACPI_POWER_REQUIRED_RIGHTS, KB2_ACPI_POWER_NATIVE_HANDLE_ROLE_DEVICE,
        PACHA_PLATFORM_DEVICE_ACPI_EC, PACHA_PLATFORM_ECDT, &controller);
}

struct gpio_lease { uintptr_t address; size_t bytes; pacha_fd_t fd; };
struct gpio_community {
    unsigned index;
    struct gpio_lease leases[16];
};
static struct gpio_community communities[5];
static struct kobox_mmio_host gpio_windows[5];

static int gpio_map(void *context, void *address, uint64_t physical, size_t length,
                    unsigned protection, enum kobox_mmio_cache cache)
{
    struct gpio_community *community = context;
    const unsigned i = community->index;
    const uint64_t start = gpio.resources.windows[i].start, bytes = gpio.resources.windows[i].bytes;
    if (!length || physical < start || length > bytes || physical - start > bytes - length ||
        !(protection & KOBOX_LINUX_MEMORY_READ) ||
        protection & ~(KOBOX_LINUX_MEMORY_READ | KOBOX_LINUX_MEMORY_WRITE) ||
        (cache != KOBOX_MMIO_UC && cache != KOBOX_MMIO_UC_MINUS)) return -EINVAL;
    uint64_t flags = PACHA_CAPSULE_MMIO_REPLACE_EXISTING;
    if (!(protection & KOBOX_LINUX_MEMORY_WRITE)) flags |= PACHA_CAPSULE_MMIO_READ_ONLY;
    if (cache == KOBOX_MMIO_UC_MINUS) flags |= PACHA_CAPSULE_MMIO_CACHE_UC_MINUS;
    for (size_t n = 0; n < sizeof(community->leases) / sizeof(community->leases[0]); ++n) {
        struct gpio_lease *lease = &community->leases[n];
        if (lease->bytes) continue;
        long fd = pacha_syscall6(PACHA_CAPSULE_SYSCALL_DERIVE_MMIO, PH_GPIO_DEVICE_FD, i,
            (uintptr_t)address, length, flags, physical - start);
        if (fd < 16 || fd >= PACHA_THREAD_SELF_FD) return -EIO;
        *lease = (struct gpio_lease){(uintptr_t)address, length, fd};
        return 0;
    }
    return -ENOSPC;
}

static int gpio_unmap(void *context, void *address, size_t length)
{
    struct gpio_community *community = context;
    for (size_t n = 0; n < sizeof(community->leases) / sizeof(community->leases[0]); ++n) {
        struct gpio_lease *lease = &community->leases[n];
        if (!length || lease->bytes != length || lease->address != (uintptr_t)address) continue;
        if (pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, lease->fd)) return -EIO;
        *lease = (struct gpio_lease){0};
        return 0;
    }
    return -ENOENT;
}

static int read_register(unsigned space, uint64_t address, unsigned width, uint64_t *value)
{
    if (space == 0) {
        const struct ph_power_register *regs = (const void *)PH_POWER_REGISTERS_ADDRESS;
        if (!value || (width != 8 && width != 16 && width != 32 && width != 64)) return -EINVAL;
        volatile void *reg = ph_gpio_register(&gpio, address, width);
        if (reg) {
            *value = ph_gpio_load(reg, width);
            return 0;
        }
        size_t slot = register_count;
        for (size_t i = 0; i < register_count; ++i) {
            if (regs[i].mask || address < regs[i].address || width / 8 > regs[i].bytes ||
                address - regs[i].address > regs[i].bytes - width / 8) continue;
            if (slot == register_count || regs[i].bytes < regs[slot].bytes) slot = i;
        }
        /* GPU readiness can add AML-derived private bytes after boot. */
        const struct pacha_ipc_msg request = slot == register_count ?
            (struct pacha_ipc_msg){.word0 = address, .word2 = width / 8,
                                   .word3 = PH_POWER_VIDEO_SHADOW_READ} :
            (struct pacha_ipc_msg){.word0 = slot, .word1 = address - regs[slot].address,
                                   .word2 = width / 8};
        struct pacha_ipc_msg response = {0};
        long status = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_CALL, PH_POWER_REGISTER_FD,
            &request, &response, PACHA_FD_WAIT_FOREVER, PACHA_WAIT_UNINTERRUPTIBLE, NULL);
        if (status || response.word0) return -EACCES;
        *value = response.word1;
        return 0;
    }
    if (space == 2) {
        if (address >> 48 || (address & UINT64_C(0xf0000000))) return -EINVAL;
        return pacha_acpi_pci_read(pci_records, pci_count, address >> 32, (address >> 20) & 255,
            (address >> 15) & 31, (address >> 12) & 7, address & 4095, width, value);
    }
    if (space != 1 || address > UINT16_MAX || (width != 8 && width != 16) || !value) return -EACCES;
    uint32_t result;
    int status = pacha_capsule_io_read(controller, address, width / 8, &result);
    if (!status) *value = result;
    return status;
}

static int write_register(unsigned space, uint64_t address, unsigned width, uint64_t value)
{
    volatile void *reg = space == 0 ? ph_gpio_register(&gpio, address, width) : NULL;
    if (reg) {
        switch (width) {
        case 8: *(volatile uint8_t *)reg = value; break;
        case 16: *(volatile uint16_t *)reg = value; break;
        case 32: *(volatile uint32_t *)reg = value; break;
        case 64: *(volatile uint64_t *)reg = value; break;
        }
        return 0;
    }
    if (space == 0 && (width == 16 || width == 32 || width == 64)) {
        const struct ph_power_register *regs = (const void *)PH_POWER_REGISTERS_ADDRESS;
        for (size_t i = 0; i < register_count; ++i) {
            if (regs[i].address != address || regs[i].mask != 255 ||
                regs[i].value != (uint8_t)value) continue;
            struct pacha_ipc_msg req = {.word0 = i, .word1 = width / 8, .word2 = value,
                .word3 = PH_POWER_PRIVATE_STORE}, reply = {0};
            long err = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_CALL, PH_POWER_REGISTER_FD,
                &req, &reply, PACHA_FD_WAIT_FOREVER, PACHA_WAIT_UNINTERRUPTIBLE, NULL);
            return err || reply.word0 ? -EACCES : 0;
        }
        return -EACCES;
    }
    if (space == 0 && width == 8 && value <= UINT8_MAX) {
        const struct ph_power_register *regs = (const void *)PH_POWER_REGISTERS_ADDRESS;
        for (size_t i = 0; i < register_count; i++) {
            if (regs[i].address != address || !regs[i].mask || (value & regs[i].mask) != regs[i].value) continue;
            const struct pacha_ipc_msg request = {.word0 = i, .word2 = value, .word3 = 1};
            struct pacha_ipc_msg response = {0};
            long status = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_CALL, PH_POWER_REGISTER_FD,
                &request, &response, PACHA_FD_WAIT_FOREVER, PACHA_WAIT_UNINTERRUPTIBLE, NULL);
            return status || response.word0 ? -EACCES : 0;
        }
        struct pacha_ipc_msg request = {.word0 = address, .word2 = value, .word3 = PH_POWER_QUERY_STORE};
        struct pacha_ipc_msg reply = {0};
        long status = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_CALL, PH_POWER_REGISTER_FD,
            &request, &reply, PACHA_FD_WAIT_FOREVER, PACHA_WAIT_UNINTERRUPTIBLE, NULL);
        return status || reply.word0 ? -EACCES : 0;
    }
    if (space != 1 || address > UINT16_MAX || width != 8 || value > UINT8_MAX) return -EACCES;
    return pacha_capsule_io_write(controller, address, 1, value);
}

static int publish_supply(const char *data, size_t bytes)
{
    if (!bytes || bytes > PH_PAGE_SIZE) return -EINVAL;
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_CLOSE;
    pacha_fd_t fd = pacha_syscall3(PACHA_FD_SYSCALL_VMO_CREATE, PH_PAGE_SIZE, rights, 0);
    if (fd < 16) return -ENOMEM;
    long page = pacha_syscall6(PACHA_VM_SYSCALL_MMAP, fd, 0, PH_PAGE_SIZE,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    int err = -ENOMEM;
    if (page > 0 && !(page & (PH_PAGE_SIZE - 1))) {
        memcpy((void *)page, data, bytes);
        pacha_syscall2(PACHA_VM_SYSCALL_MUNMAP, page, PH_PAGE_SIZE);
        struct pacha_ipc_fd grant = {.fd = fd, .rights = PACHA_FD_RIGHT_MAP_READ |
            PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_CLOSE};
        struct pacha_ipc_msg request = {.word0 = bytes, .word3 = PH_POWER_SUPPLY_PUBLISH,
            .fds = &grant, .fd_count = 1}, reply = {0};
        long status = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_CALL, PH_POWER_REGISTER_FD,
            &request, &reply, PACHA_FD_WAIT_FOREVER, PACHA_WAIT_UNINTERRUPTIBLE, NULL);
        err = status ? -EIO : (int)reply.word0;
    }
    pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, fd);
    return err;
}

static int mask_line(struct platform_line *line, int masked)
{
    if (masked) return pacha_capsule_irq_set_mask(line->irq.fd, 1);
    return pacha_capsule_sci_rearm(line->irq.fd,
        atomic_load_explicit(&line->delivered, memory_order_acquire));
}

static int sci_mask(int masked) { return mask_line(&sci, masked); }
static int gpio_mask(int masked) { return mask_line(&gpio_irq, masked); }

/* The IRQ lease lives until this power sandbox exits. Closing the process
 * retires its IRQ FD and drains the route before the next owner can claim it. */
static void *collect_line(void *arg)
{
    struct platform_line *line = arg;
    uint64_t seen = line->irq.count;
    for (;;) {
        struct pacha_pollfd fd = {.fd = line->irq.fd,
            .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
        PH_CHECK(pacha_syscall3(PACHA_FD_SYSCALL_WAIT_MANY, (uintptr_t)&fd, 1, PACHA_FD_WAIT_FOREVER) > 0);
        PH_CHECK(!(fd.revents & PACHA_FD_EVENT_HANGUP));
        if (!(fd.revents & PACHA_FD_EVENT_READABLE)) continue;
        uint64_t next;
        int status = pacha_capsule_irq_poll(line->irq.fd, seen, &next);
        if (status == -PACHA_SYSCALL_ERR_NOT_READY) continue;
        PH_OK(status);
        seen = next;
        atomic_store_explicit(&line->delivered, next, memory_order_release);
        atomic_fetch_or_explicit(&pending_lines, line->pending_bit, memory_order_release);
        PH_OK(ph_task_ops.cpu_notify(0, KOBOX_LINUX_TASK_DEVICE_IRQ));
    }
}

static int map_read_only(pacha_fd_t fd, size_t bytes, const void **view)
{
    struct pacha_fd_info info;
    if (!bytes || bytes > SIZE_MAX - (PH_PAGE_SIZE - 1) ||
        pacha_syscall2(PACHA_FD_SYSCALL_GET_INFO, fd, (uintptr_t)&info) ||
        info.kind != PACHA_FD_KIND_VMO || bytes > info.size || info.size - bytes >= PH_PAGE_SIZE || !(info.rights & PACHA_FD_RIGHT_MAP_READ) ||
        (info.rights & (PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_WRITE)))
        return -EACCES;
    const uint64_t length = (bytes + PH_PAGE_SIZE - 1) & ~(uint64_t)(PH_PAGE_SIZE - 1);
    long mapping = pacha_syscall6(PACHA_VM_SYSCALL_MMAP, fd, 0, length,
        PACHA_PROT_READ, PACHA_MMAP_SHARED, 0);
    if (mapping <= 0 || ((uint64_t)mapping & (PH_PAGE_SIZE - 1))) return -ENOMEM;
    *view = (void *)(uintptr_t)mapping;
    return 0;
}

int ph_power_prepare(struct kobox_linux_boot_layout *layout)
{
    const struct ph_power_sandbox_config *config = (void *)PH_SANDBOX_CONFIG_ADDRESS;
    if (controller < 16 || config->pci_bytes % sizeof(*pci_records)) return -EINVAL;
    if (config->register_count > SIZE_MAX / sizeof(struct ph_power_register)) return -EINVAL;
    register_count = config->register_count;
    const void *pci;
    int error = map_read_only(PH_POWER_PCI_FD, config->pci_bytes, &pci);
    if (error) return error;
    if (config->has_gpio) {
        error = ph_gpio_open(&gpio, PH_GPIO_DEVICE_FD, 1);
        if (error) return error;
        for (size_t i = 0; i < gpio.resources.count; ++i) {
            communities[i].index = i;
            gpio_windows[i] = (struct kobox_mmio_host){.context = &communities[i],
                .start = gpio.resources.windows[i].start, .length = gpio.resources.windows[i].bytes,
                .map = gpio_map, .unmap = gpio_unmap};
        }
        layout->gpio_windows = gpio_windows;
        layout->gpio_window_count = gpio.resources.count;
    }
    pci_records = pci;
    pci_count = config->pci_bytes / sizeof(*pci_records);
    error = map_read_only(PH_POWER_TABLES_FD, config->snapshot_bytes, &layout->acpi_snapshot);
    if (error) return error;
    int status = pacha_capsule_device_derive_irq(controller, PACHA_CAPSULE_IRQ_AUTO, 0, 0, &sci.irq);
    if (status) return status;
    atomic_init(&sci.delivered, sci.irq.count);
    layout->platform_irq_pending = take_pending_lines;
    layout->acpi_snapshot_size = config->snapshot_bytes;
    int (**publisher)(const char *, size_t) = ph_image_lookup(&ph_core, "kobox_power_publish");
    if (!publisher) return -ENOENT;
    *publisher = publish_supply;
    layout->acpi_read = read_register;
    layout->acpi_write = write_register;
    layout->acpi_sci_mask = sci_mask;
    if (config->has_gpio) {
        struct pacha_fd_info info = {0};
        if (pacha_syscall2(PACHA_FD_SYSCALL_GET_INFO, PH_GPIO_DEVICE_FD, (uintptr_t)&info)) return -EIO;
        if (info.rights & PACHA_FD_RIGHT_DERIVE_IRQ) {
            struct pacha_capsule_irq_route route;
            status = pacha_capsule_device_derive_irq(PH_GPIO_DEVICE_FD, PACHA_CAPSULE_IRQ_AUTO, 0, 0, &gpio_irq.irq);
            if (status) return status;
            status = pacha_capsule_irq_route(gpio_irq.irq.fd, &route);
            if (status) return status;
            layout->gpio_gsi = route.hwirq;
            layout->gpio_irq_mask = gpio_mask;
            atomic_init(&gpio_irq.delivered, gpio_irq.irq.count);
            if (!ph_thread_create(collect_line, &gpio_irq)) return -ENOMEM;
        }
    }
    return ph_thread_create(collect_line, &sci) ? 0 : -ENOMEM;
}
