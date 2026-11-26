/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_GPIO_MMIO_H
#define PACHA_KOBOX_GPIO_MMIO_H
#include <pacha/syscall.h>
#include <pacha/capsule.h>
#include <errno.h>

struct ph_gpio_view {
    struct pacha_gpio_windows resources;
    struct { uintptr_t base; pacha_fd_t lease; } views[5];
};

static inline void ph_gpio_release(struct ph_gpio_view *view)
{
    for (size_t i = 0; i < view->resources.count; ++i) {
        if (view->views[i].lease >= 16)
            pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, view->views[i].lease);
        if (view->views[i].base)
            pacha_syscall2(PACHA_VM_SYSCALL_MUNMAP, view->views[i].base, view->resources.windows[i].bytes);
    }
    *view = (struct ph_gpio_view){0};
}

static inline int ph_gpio_open(struct ph_gpio_view *view, pacha_fd_t fd, int writable)
{
    if (pacha_syscall3(PACHA_FD_SYSCALL_IOCTL, fd, PACHA_IOCTL_GPIO_WINDOWS, (uintptr_t)&view->resources) ||
        !view->resources.count || view->resources.count > 5) return -ENODEV;
    for (size_t i = 0; i < view->resources.count; ++i) {
        size_t bytes = view->resources.windows[i].bytes;
        long va = pacha_syscall6(PACHA_VM_SYSCALL_MMAP, 0, 0, bytes, 0,
            PACHA_MMAP_PRIVATE | PACHA_MMAP_ANONYMOUS | PACHA_MMAP_NORESERVE, 0);
        if (va < 4096 || va % 4096) goto fail;
        view->views[i].base = va;
        long lease = pacha_syscall6(PACHA_CAPSULE_SYSCALL_DERIVE_MMIO, fd, i, va, bytes,
            PACHA_CAPSULE_MMIO_REPLACE_EXISTING | (writable ? 0 : PACHA_CAPSULE_MMIO_READ_ONLY), 0);
        if (lease < 16 || lease >= PACHA_THREAD_SELF_FD) goto fail;
        view->views[i].lease = lease;
    }
    return 0;
fail:
    ph_gpio_release(view);
    return -EIO;
}

static inline volatile void *ph_gpio_register(const struct ph_gpio_view *view, uint64_t address, unsigned width)
{
    if ((width != 8 && width != 16 && width != 32 && width != 64) || address % (width / 8)) return NULL;
    for (size_t i = 0; i < view->resources.count; ++i) {
        uint64_t base = view->resources.windows[i].start, bytes = view->resources.windows[i].bytes;
        if (address >= base && bytes >= width / 8 && address - base <= bytes - width / 8)
            return (volatile void *)(view->views[i].base + (address - base));
    }
    return NULL;
}

static inline uint64_t ph_gpio_load(volatile void *reg, unsigned width)
{
    switch (width) {
    case 8: return *(volatile uint8_t *)reg;
    case 16: return *(volatile uint16_t *)reg;
    case 32: return *(volatile uint32_t *)reg;
    default: return *(volatile uint64_t *)reg;
    }
}
#endif
