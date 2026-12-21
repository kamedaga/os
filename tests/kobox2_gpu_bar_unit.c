/* SPDX-License-Identifier: MIT */
/* Call/ownership oracle, not evidence of native MMIO or hardware execution. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../userland/kobox2_adapter/gpu_bar.c"

#define BASE UINT64_C(0x200000000)
#ifndef BAR_BASE
#define BAR_BASE UINT64_C(0x120000000)
#endif
#define DEVICE_FD 224

static unsigned calls, derives;
static long derive_result = 100;
static uint64_t last_bar, last_offset, last_flags;
static uintptr_t last_target;
static size_t last_length;
static unsigned long export_refusal_reason, export_refusal_bar;
static unsigned long export_refusal_first, export_refusal_last;
static long export_refusal_status;
void ph_boot_log_gpu_bar_export_failure(unsigned long reason, long status,
    unsigned long bar, unsigned long protection, unsigned long cache,
    unsigned long page_count, unsigned long first_page,
    unsigned long last_page) {
    (void)protection; (void)cache; (void)page_count;
    export_refusal_reason = reason;
    export_refusal_status = status;
    export_refusal_bar = bar;
    export_refusal_first = first_page;
    export_refusal_last = last_page;
}

long pacha_syscall6(uint64_t number, uint64_t fd, uint64_t bar, uint64_t target,
    uint64_t length, uint64_t flags, uint64_t offset) {
    ++calls;
    ++derives;
    assert(number == PACHA_CAPSULE_SYSCALL_DERIVE_MMIO && fd == DEVICE_FD);
    last_bar = bar;
    last_offset = offset;
    last_flags = flags;
    last_target = target;
    last_length = length;
    return derive_result;
}

int main(void)
{
    struct ph_pci pci = {.admitted = 1, .config.device_fd = DEVICE_FD,
        .bars = {{BAR_BASE, 0x4000, BAR_BASE + 0x3fff}}};
    uint64_t export_pages[] = {BAR_BASE / 4096 + 3, BAR_BASE / 4096};
    assert(ph_pci_export_pages(&pci, export_pages, 2, 3, KOBOX_MMIO_WC) == 100);
    assert(export_pages[0] == 0x3000 && export_pages[1] == 0);
    assert(last_bar == 0 && last_length == 8192 && !last_offset);
    assert(last_flags == (PACHA_CAPSULE_MMIO_EXPORT_VMO | PACHA_CAPSULE_MMIO_CACHE_WC));
    export_pages[0] = BAR_BASE / 4096;
    assert(ph_pci_export_pages(&pci, export_pages, 1, 1, KOBOX_MMIO_UC) == 100);
    assert(last_flags & PACHA_CAPSULE_MMIO_READ_ONLY);
    export_pages[0] = BAR_BASE / 4096;
    export_pages[1] = UINT64_MAX;
    const unsigned int export_calls = calls;
    assert(ph_pci_export_pages(&pci, export_pages, 2, 3, KOBOX_MMIO_WC) == PACHA_SYSCALL_ERR_INVALID);
    assert(ph_pci_export_pages(&pci, export_pages, 1, 3, KOBOX_MMIO_WB) == PACHA_SYSCALL_ERR_INVALID);
    assert(ph_pci_export_pages(&pci, export_pages, 1, 2, KOBOX_MMIO_WC) == PACHA_SYSCALL_ERR_INVALID);
    export_pages[1] = 0x30000000 / 4096;
    assert(ph_pci_export_pages(&pci, export_pages, 2, 3, KOBOX_MMIO_WC) == PACHA_SYSCALL_ERR_INVALID);
    assert(export_refusal_reason == 2 && export_refusal_bar == KOBOX_PCI_MEMORY_WINDOWS &&
        export_refusal_status == PACHA_SYSCALL_ERR_INVALID &&
        export_refusal_first == BAR_BASE / 4096 &&
        export_refusal_last == 0x30000000 / 4096);
    assert(calls == export_calls && export_pages[0] == BAR_BASE / 4096);
    derive_result = PACHA_SYSCALL_ERR_INVALID;
    assert(ph_pci_export_pages(&pci, export_pages, 1, 3, KOBOX_MMIO_WC) ==
        PACHA_SYSCALL_ERR_INVALID);
    assert(export_refusal_reason == 3 && export_refusal_bar == 0 &&
        export_refusal_first == BAR_BASE / 4096);
    puts("PASS GPU BAR page export");
}
