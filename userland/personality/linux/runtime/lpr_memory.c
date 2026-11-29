#include "lpr_memory.h"
#include "lpr_isolation.h"
#include "lpr_filed_internal.h"
#include "lpr_mlock.h"
#include "lpr_fault_diag.h"

#include <pachaos/abi.h>

enum {
    LPR_BRK_RESERVE_SIZE = 64ull * 1024ull * 1024ull,
    LPR_LINUX_MREMAP_MAYMOVE = 1ull << 0,
    LPR_LINUX_MREMAP_FIXED = 1ull << 1,
    LPR_LINUX_MREMAP_DONTUNMAP = 1ull << 2,
};

int64_t lpr_linux_mremap(
    uint64_t old_address,
    uint64_t old_size,
    uint64_t new_size,
    uint64_t flags,
    uint64_t new_address)
{
    const uint64_t supported_flags =
        LPR_LINUX_MREMAP_MAYMOVE | LPR_LINUX_MREMAP_FIXED;
    if ((flags & ~supported_flags) != 0 ||
        (flags & LPR_LINUX_MREMAP_DONTUNMAP) != 0 ||
        ((flags & LPR_LINUX_MREMAP_FIXED) != 0 &&
         (flags & LPR_LINUX_MREMAP_MAYMOVE) == 0))
    {
        return -LPR_LINUX_EINVAL;
    }

    /* The existing CapabilityOS VM ABI intentionally uses the Linux bit
     * values for MAYMOVE and FIXED.  Linux ignores the fifth syscall argument
     * unless FIXED is set; do not forward an unspecified register value. */
    const uint64_t target =
        (flags & LPR_LINUX_MREMAP_FIXED) != 0 ? new_address : 0;
    const int64_t lock_status=lpr_mlock_vm_begin();
    if (lock_status) return lock_status;
    if (lpr_mlock_overlaps(old_address,old_size) ||
        (target && lpr_mlock_overlaps(target,new_size))) {
        /* Moving a locked mapping needs lock/limit propagation as well as a
         * VM move. Until that is implemented, preserve its residency contract. */
        lpr_mlock_vm_end();
        return -LPR_LINUX_EOPNOTSUPP;
    }
    /* A nonmoving extension preserves every byte of the old mapping, even
     * when the occupied tail makes the call fail. No executable name can
     * become stale. This is also how musl probes the initial stack. */
    const int changes_old_mapping = (flags & LPR_LINUX_MREMAP_MAYMOVE) ||
        new_size < old_size;
    if (changes_old_mapping) lpr_fault_map_begin(old_address, old_size);
    if (target) lpr_fault_map_begin(target, new_size);
    const int64_t result = lpr_drm_native_mremap(
        old_address,
        old_size,
        new_size,
        flags,
        target);
    if (target) lpr_fault_map_end();
    if (changes_old_mapping) lpr_fault_map_end();
    lpr_mlock_vm_end();
    if (result >= 4096) {
        return result;
    }
    return pacha_kernel_status_to_errno(result);
}

static uint64_t align_up_page(uint64_t value)
{
    const uint64_t mask = 4095ull;
    if (value > UINT64_MAX - mask) {
        return 0;
    }
    return (value + mask) & ~mask;
}

static char *append_text(char *out, const char *end, const char *text)
{
    while (out < end && *text != '\0') {
        *out++ = *text++;
    }
    return out;
}

static char *append_u64(char *out, const char *end, uint64_t value)
{
    char digits[20];
    unsigned int count = 0;
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0 && count < sizeof(digits));
    while (out < end && count != 0) {
        *out++ = digits[--count];
    }
    return out;
}

static char *append_i64(char *out, const char *end, int64_t value)
{
    uint64_t magnitude = (uint64_t)value;
    if (value < 0) {
        if (out < end) {
            *out++ = '-';
        }
        magnitude = (~magnitude) + 1u;
    }
    return append_u64(out, end, magnitude);
}

static void log_brk_init_failure(int64_t status)
{
    char line[96];
    char *out = line;
    const char *end = line + sizeof(line);
    out = append_text(out, end, "[lpr] brk init failure status=");
    out = append_i64(out, end, status);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}

static void log_brk_limit(uint64_t requested, uint64_t aligned)
{
    char line[192];
    char *out = line;
    const char *end = line + sizeof(line);
    out = append_text(out, end, "[lpr] brk limit requested=");
    out = append_u64(out, end, requested);
    out = append_text(out, end, " aligned=");
    out = append_u64(out, end, aligned);
    out = append_text(out, end, " base=");
    out = append_u64(out, end, lpr_brk_base);
    out = append_text(out, end, " current=");
    out = append_u64(out, end, lpr_brk_current);
    out = append_text(out, end, " limit=");
    out = append_u64(out, end, lpr_brk_limit);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}

static int init_brk(void)
{
    if (lpr_brk_base != 0) {
        return 0;
    }
    /* The brk heap is guest memory, never runtime-private. */
    const int64_t mapped = lpr_guest_vm_mmap(
        0,
        0,
        LPR_BRK_RESERVE_SIZE,
        PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS | PACHAOS_MMAP_NORESERVE,
        0);
    if (mapped < 4096) {
        log_brk_init_failure(mapped);
        return -1;
    }
    lpr_brk_base = (uint64_t)mapped;
    lpr_brk_current = lpr_brk_base;
    lpr_brk_limit = lpr_brk_base + LPR_BRK_RESERVE_SIZE;
    if (lpr_brk_limit < lpr_brk_base) {
        lpr_brk_base = 0;
        lpr_brk_current = 0;
        lpr_brk_limit = 0;
        return -1;
    }
    return 0;
}

int64_t lpr_linux_brk(uint64_t requested)
{
    if (init_brk() != 0) {
        return 0;
    }
    if (requested == 0) {
        return (int64_t)lpr_brk_current;
    }
    const uint64_t aligned = align_up_page(requested);
    if (aligned == 0 || requested < lpr_brk_base || aligned > lpr_brk_limit) {
        log_brk_limit(requested, aligned);
        return (int64_t)lpr_brk_current;
    }
    lpr_brk_current = requested;
    return (int64_t)lpr_brk_current;
}
