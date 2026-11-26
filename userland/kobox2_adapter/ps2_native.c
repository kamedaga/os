/* SPDX-License-Identifier: MIT */
#include "ps2_native.h"
#include "host.h"
#include "platform_grant.h"
#include "boot/ps2_port.h"
#include <kobox2/platform_device_layout.h>
#include <pacha/capsule.h>
#include <errno.h>
#include <string.h>

static pacha_fd_t controller_fd = -1;
static struct pacha_capsule_irq ps2_irq;
static pacha_fd_t stop_fd = -1;
static struct ph_task *collector;
static atomic_bool stopping;

int ph_ps2_grant_take(struct ph_bootstrap_receiver *bundle,
    const struct ph_package *package, const struct ph_platform_authority *authority)
{
    static const uint8_t schema[32] = KB2_PLATFORM_DEVICE_SCHEMA_SHA256_BYTES;
    return ph_platform_grant_take(bundle, package, authority, schema,
        KB2_PLATFORM_DEVICE_REQUIRED_RIGHTS, KB2_PLATFORM_DEVICE_NATIVE_HANDLE_ROLE_DEVICE,
        PACHA_PLATFORM_DEVICE_I8042, PACHA_PLATFORM_FADT_8042, &controller_fd);
}

static int read_port(void *context, uint16_t port, uint8_t *value)
{
    (void)context;
    uint32_t data;
    int result = pacha_capsule_io_read(controller_fd, port, 1, &data);
    if (!result) *value = (uint8_t)data;
    return result;
}

static int write_port(void *context, uint16_t port, uint8_t value)
{
    (void)context;
    return pacha_capsule_io_write(controller_fd, port, 1, value);
}

static int mask_irq(void *context, int masked)
{
    (void)context;
    return pacha_capsule_irq_set_mask(ps2_irq.fd, (unsigned)masked);
}

static void *collect_irqs(void *context)
{
    (void)context;
    while (!atomic_load_explicit(&stopping, memory_order_acquire)) {
        struct pacha_pollfd fds[2] = {
            {.fd = ps2_irq.fd, .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP},
            {.fd = stop_fd, .events = PACHA_FD_EVENT_READABLE},
        };
        PH_CHECK(pacha_syscall3(PACHA_FD_SYSCALL_WAIT_MANY,
            (uintptr_t)fds, 2, PACHA_FD_WAIT_FOREVER) > 0);
        if (atomic_load_explicit(&stopping, memory_order_acquire)) break;
        PH_CHECK(!(fds[0].revents & PACHA_FD_EVENT_HANGUP));
        if (fds[0].revents & PACHA_FD_EVENT_READABLE) {
            uint64_t next = ps2_irq.count;
            int result = pacha_capsule_irq_poll(ps2_irq.fd, ps2_irq.count, &next);
            if (!result && next != ps2_irq.count) {
                ps2_irq.count = next;
                PH_OK(ph_task_ops.cpu_notify(0, KOBOX_LINUX_TASK_DEVICE_IRQ));
            } else {
                PH_CHECK(result == -PACHA_SYSCALL_ERR_NOT_READY);
            }
        }
    }
    return NULL;
}

static int quiesce_irq(void *context)
{
    (void)context;
    int result = mask_irq(NULL, 1);
    if (result) return result;
    if (collector) {
        atomic_store_explicit(&stopping, true, memory_order_release);
        const uint64_t one = 1;
        if (pacha_syscall3(PACHA_FD_SYSCALL_WRITE, stop_fd,
                (uintptr_t)&one, sizeof(one)) != sizeof(one)) return -EIO;
        result = ph_thread_join(collector);
        if (result) return result;
        collector = NULL;
    }
    return pacha_capsule_irq_quiesce(ps2_irq.fd);
}

int ph_ps2_prepare(void *core)
{
    if (!core || controller_fd < 16) return -EINVAL;
    int result = pacha_capsule_device_derive_irq(controller_fd, PACHA_CAPSULE_IRQ_AUTO, 0, 0, &ps2_irq);
    if (result) return result;
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_READ | PACHA_FD_RIGHT_WRITE | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL;
    stop_fd = (pacha_fd_t)pacha_syscall3(PACHA_FD_SYSCALL_EVENTFD_CREATE,
        0, rights, PACHA_FD_FLAG_NONBLOCK);
    if (stop_fd < 16) return -ENOMEM;
    int (*configure)(const struct kobox_linux_ps2_host *);
    void *symbol = ph_image_lookup(core, "kobox_linux_ps2_configure");
    if (!symbol) return -ENOENT;
    memcpy(&configure, &symbol, sizeof(configure));
    const struct kobox_linux_ps2_host host = {.size = sizeof(host),
        .read = read_port, .write = write_port, .mask = mask_irq, .quiesce = quiesce_irq};
    result = configure(&host);
    if (result) return result;
    collector = ph_thread_create(collect_irqs, NULL);
    return collector ? 0 : -ENOMEM;
}
