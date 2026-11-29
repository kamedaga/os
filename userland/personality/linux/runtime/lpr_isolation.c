/* SPDX-License-Identifier: MIT */
#include "lpr_isolation.h"

#if LPR_ISOLATION_ENABLED
#include "lpr_filed_internal.h"
#include <pacha/abi.h>
#include <pacha/native_syscall_retry.h>
#include "../decoder/patch_scan.h"
#include <personality/lpr_prctl.h>
#include "support/string.h"

static uint64_t page_span(uint64_t size)
{
    return size > UINT64_MAX - 4095u ? 0 : (size + 4095u) & ~UINT64_C(4095);
}

/* The whole page span, not only the byte length, must stay in the guest
 * range: the kernel operates on pages. */
static int guest_span_ok(uint64_t address, uint64_t size)
{
    const uint64_t span = page_span(size);
    return span && !(address & 4095u) && lpr_guest_range_ok(address, span);
}

static int64_t native_mprotect(uint64_t address, uint64_t size, uint64_t prot)
{
    return pacha_native_syscall_retry6(PACHAOS_SYSCALL_MPROTECT, address, size,
        prot, 0, 0, 0).status;
}

static int vm_query(uint64_t cursor, pacha_vm_mapping_info_t *record)
{
    return pacha_native_syscall_retry6(PACHA_VM_SYSCALL_QUERY, cursor,
        (uint64_t)(uintptr_t)record, sizeof(*record), 0, 0, 0).status == 0;
}

/* ISOLATION.md "RWX memory". The ranges the guest holds as
 * PROT_READ|PROT_WRITE|PROT_EXEC, sorted and disjoint (touching ranges are
 * merged). Their pages are natively either RW or RX, never both. rwx_lock
 * is taken inside the VM lock and the DRM mapping lock and alone by the
 * fault path; it is held across every native change of guest mappings, so
 * the table and the native protections change together. A fork child
 * inherits the table with the copied address space. */
enum { RWX_SLOTS = 256 };
static volatile uint32_t rwx_lock;
static struct { uint64_t start, end; } rwx_range[RWX_SLOTS];
static uint32_t rwx_count;

static int is_rwx(uint64_t prot)
{
    return (prot & (PACHAOS_PROT_WRITE | PACHAOS_PROT_EXEC)) ==
        (PACHAOS_PROT_WRITE | PACHAOS_PROT_EXEC);
}

/* The first range that ends after address. */
static uint32_t rwx_after_locked(uint64_t address)
{
    uint32_t i = 0;
    while (i < rwx_count && rwx_range[i].end <= address) ++i;
    return i;
}

static int rwx_find_locked(uint64_t address, uint64_t *start, uint64_t *end)
{
    const uint32_t i = rwx_after_locked(address);
    if (i == rwx_count || rwx_range[i].start > address) return 0;
    *start = rwx_range[i].start;
    *end = rwx_range[i].end;
    return 1;
}

/* Forgetting needs a slot only when it splits a range in two. */
static int rwx_forget_room_locked(uint64_t start, uint64_t end)
{
    const uint32_t i = rwx_after_locked(start);
    return rwx_count < RWX_SLOTS || i == rwx_count ||
        !(rwx_range[i].start < start && rwx_range[i].end > end);
}

static void rwx_forget_locked(uint64_t start, uint64_t end)
{
    uint32_t i = rwx_after_locked(start);
    if (i < rwx_count && rwx_range[i].start < start) {
        if (rwx_range[i].end > end) {
            for (uint32_t j = rwx_count; j > i + 1; --j) rwx_range[j] = rwx_range[j - 1];
            rwx_range[i + 1].start = end;
            rwx_range[i + 1].end = rwx_range[i].end;
            rwx_range[i].end = start;
            __atomic_store_n(&rwx_count, rwx_count + 1, __ATOMIC_RELEASE);
            return;
        }
        rwx_range[i].end = start;
        ++i;
    }
    uint32_t j = i;
    while (j < rwx_count && rwx_range[j].end <= end) ++j;
    if (j < rwx_count && rwx_range[j].start < end) rwx_range[j].start = end;
    if (j == i) return;
    for (uint32_t k = j; k < rwx_count; ++k) rwx_range[k - (j - i)] = rwx_range[k];
    __atomic_store_n(&rwx_count, rwx_count - (j - i), __ATOMIC_RELEASE);
}

/* Adding needs a slot only when it touches no range. */
static int rwx_add_room_locked(uint64_t start, uint64_t end)
{
    uint32_t i = 0;
    while (i < rwx_count && rwx_range[i].end < start) ++i;
    return rwx_count < RWX_SLOTS || (i < rwx_count && rwx_range[i].start <= end);
}

static void rwx_add_locked(uint64_t start, uint64_t end)
{
    uint32_t i = 0;
    while (i < rwx_count && rwx_range[i].end < start) ++i;
    uint32_t j = i;
    for (; j < rwx_count && rwx_range[j].start <= end; ++j) {
        if (rwx_range[j].start < start) start = rwx_range[j].start;
        if (rwx_range[j].end > end) end = rwx_range[j].end;
    }
    if (j == i) {
        for (uint32_t k = rwx_count; k > i; --k) rwx_range[k] = rwx_range[k - 1];
        rwx_range[i].start = start;
        rwx_range[i].end = end;
        __atomic_store_n(&rwx_count, rwx_count + 1, __ATOMIC_RELEASE);
        return;
    }
    rwx_range[i].start = start;
    rwx_range[i].end = end;
    for (uint32_t k = j; k < rwx_count; ++k) rwx_range[k - (j - i - 1)] = rwx_range[k];
    __atomic_store_n(&rwx_count, rwx_count - (j - i - 1), __ATOMIC_RELEASE);
}

/* The executable pages of [start, end) that lie in a logical RWX range
 * become RW. Native mprotect takes one VMA, so this walks them. */
static int64_t rwx_make_writable_locked(uint64_t start, uint64_t end)
{
    for (uint32_t i = rwx_after_locked(start); i < rwx_count && rwx_range[i].start < end; ++i) {
        uint64_t cursor = rwx_range[i].start > start ? rwx_range[i].start : start;
        const uint64_t stop = rwx_range[i].end < end ? rwx_range[i].end : end;
        while (cursor < stop) {
            pacha_vm_mapping_info_t record;
            if (!vm_query(cursor, &record) || record.start + record.size <= cursor) break;
            if (record.start > cursor) cursor = record.start;
            if (cursor >= stop) break;
            const uint64_t piece = record.start + record.size < stop ?
                record.start + record.size : stop;
            if (record.prot & PACHAOS_PROT_EXEC) {
                const int64_t status = native_mprotect(cursor, piece - cursor,
                    PACHAOS_PROT_READ | PACHAOS_PROT_WRITE);
                if (status) return status;
            }
            cursor = piece;
        }
    }
    return 0;
}

static int range_is_private(uint64_t start, uint64_t end)
{
    for (uint64_t cursor = start; cursor < end;) {
        pacha_vm_mapping_info_t record;
        if (!vm_query(cursor, &record) || record.start > cursor ||
            record.start + record.size <= cursor)
            return 0;
        if (record.flags & PACHAOS_MMAP_SHARED) return 0;
        cursor = record.start + record.size;
    }
    return 1;
}

static int64_t guest_mmap_locked(uint64_t fd, uint64_t address, uint64_t size,
    uint64_t prot, uint64_t flags, uint64_t offset, int fixed)
{
    const uint64_t span = page_span(size);
    if (!span) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    const int rwx = is_rwx(prot);
    /* Shared executable memory is refused, as for RX below. */
    if ((prot & PACHAOS_PROT_EXEC) && (flags & PACHAOS_MMAP_SHARED)) return -LPR_LINUX_EACCES;
    /* A placed mapping replaces what it covers: check the table's room
     * first, so a refusal leaves the old mapping. */
    if (fixed && (rwx ? !rwx_add_room_locked(address, address + span) :
            !rwx_forget_room_locked(address, address + span)))
        return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    /* Map it unexecutable; RX is granted like mprotect does, RWX on the
     * first instruction fetch. */
    const int64_t mapped = pacha_native_syscall_retry6(PACHAOS_SYSCALL_MMAP, fd,
        address, size, prot & ~(uint64_t)PACHAOS_PROT_EXEC, flags, offset).status;
    if (mapped < 4096) return mapped;
    const uint64_t start = (uint64_t)mapped, end = start + span;
    int64_t refused = 0;
    if (rwx) {
        if (!rwx_add_room_locked(start, end)) refused = (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    } else {
        if (!rwx_forget_room_locked(start, end)) refused = (int64_t)PACHA_SYSCALL_ERR_ALLOC;
        else if (prot & PACHAOS_PROT_EXEC)
            refused = lpr_isolation_exec_protect(start, span, prot, native_mprotect);
    }
    if (refused) {
        (void)pacha_native_syscall_retry6(PACHAOS_SYSCALL_MUNMAP, start, span, 0, 0, 0, 0);
        rwx_forget_locked(start, end);
        return refused;
    }
    if (rwx) rwx_add_locked(start, end);
    else rwx_forget_locked(start, end);
    return mapped;
}

/* These call the kernel directly: lpr_pacha_syscall6 would place an
 * unplaced mapping in the window. */
int64_t lpr_guest_vm_mmap(uint64_t fd, uint64_t address, uint64_t size,
    uint64_t prot, uint64_t flags, uint64_t offset)
{
    const int fixed = (flags & (PACHAOS_MMAP_FIXED | PACHAOS_MMAP_FIXED_NOREPLACE)) != 0;
    if ((flags & PACHA_PROCESS_MAP_PKEY_MASK) != 0) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    if (address && !guest_span_ok(address & ~UINT64_C(4095), size + (address & 4095u))) {
        if (fixed) return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
        address = 0;
    }
    lpr_state_lock(&rwx_lock);
    const int64_t result = guest_mmap_locked(fd, address, size, prot, flags, offset,
        fixed && address);
    lpr_state_unlock(&rwx_lock);
    return result;
}

int64_t lpr_isolation_guest_munmap(uint64_t address, uint64_t size)
{
    const uint64_t span = page_span(size);
    lpr_state_lock(&rwx_lock);
    int64_t result = (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    if (!span || address > UINT64_MAX - span || rwx_forget_room_locked(address, address + span)) {
        result = pacha_native_syscall_retry6(PACHAOS_SYSCALL_MUNMAP, address, size,
            0, 0, 0, 0).status;
        if (!result) rwx_forget_locked(address, address + span);
    }
    lpr_state_unlock(&rwx_lock);
    return result;
}

int64_t lpr_guest_vm_munmap(uint64_t address, uint64_t size)
{
    if (!guest_span_ok(address, size))
        return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    return lpr_isolation_guest_munmap(address, size);
}

static int64_t native_mremap(uint64_t address, uint64_t size, uint64_t new_size,
    uint64_t flags, uint64_t target)
{
    return pacha_native_syscall_retry6(PACHA_VM_SYSCALL_MREMAP, address, size,
        new_size, flags, target, 0).status;
}

/* The end of the run of VMAs from address that covers [address, end)
 * without a hole: end, or less where a hole starts. */
static uint64_t mapped_run_end(uint64_t address, uint64_t end, uint32_t *pieces)
{
    uint64_t cursor = address;
    *pieces = 0;
    while (cursor < end) {
        pacha_vm_mapping_info_t record;
        if (!vm_query(cursor, &record) || record.start > cursor ||
            record.start + record.size <= cursor)
            break;
        cursor = record.start + record.size;
        ++*pieces;
    }
    return cursor < end ? cursor : end;
}

/* mremap of RWX memory [address, address + span), all RW now. Switching
 * pages between RW and RX splits the native VMAs, which the kernel does not
 * merge again, while native MREMAP moves one VMA: Linux's single RWX VMA is
 * moved here one native VMA after another, each to its offset in the
 * target, so pages move without a copy as in Linux. The last one also
 * takes the growth, so it keeps its own backing (anonymous or file). The
 * caller holds the VM lock and rwx_lock, so no mapping change interleaves. */
static int64_t rwx_mremap_locked(uint64_t address, uint64_t span, uint64_t new_span,
    uint64_t flags, uint64_t target)
{
    enum { MAYMOVE = 1, FIXED = 2 };
    uint32_t pieces;
    if (mapped_run_end(address, address + span, &pieces) != address + span)
        return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    if (pieces == 1) return native_mremap(address, span, new_span, flags, target);
    if (new_span < span) {
        /* Linux shrinks in place first, then moves what is left if FIXED. */
        const int64_t cut = pacha_native_syscall_retry6(PACHAOS_SYSCALL_MUNMAP,
            address + new_span, span - new_span, 0, 0, 0, 0).status;
        if (cut) return cut;
        rwx_forget_locked(address + new_span, address + span);
        span = new_span;
        if (!(flags & FIXED)) return (int64_t)address;
        (void)mapped_run_end(address, address + span, &pieces);
    }
    pacha_vm_mapping_info_t last;
    if (!vm_query(address + span - 1u, &last)) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    const uint64_t last_start = last.start < address ? address : last.start;
    const uint64_t growth = new_span - span;
    if (!(flags & FIXED)) {
        if (!growth) return (int64_t)address;
        /* Grows in place when the pages after it are free. */
        const int64_t grown = native_mremap(last_start, address + span - last_start,
            address + span - last_start + growth, 0, 0);
        if (grown >= 4096 || !(flags & MAYMOVE)) return grown;
    }
    /* The target: FIXED replaces what is there, as Linux does; otherwise a
     * reservation the kernel places. The pieces replace it in turn. */
    const uint64_t reserve_flags = PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS |
        PACHAOS_MMAP_NORESERVE | ((flags & FIXED) ? PACHAOS_MMAP_FIXED : 0);
    const int64_t reserved = pacha_native_syscall_retry6(PACHAOS_SYSCALL_MMAP, 0,
        (flags & FIXED) ? target : 0, new_span, 0, reserve_flags, 0).status;
    if (reserved < 4096) return reserved;
    const uint64_t destination = (uint64_t)reserved;
    if (!guest_span_ok(destination, new_span)) {
        (void)pacha_native_syscall_retry6(PACHAOS_SYSCALL_MUNMAP, destination, new_span,
            0, 0, 0, 0);
        return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    }
    if (flags & FIXED) rwx_forget_locked(destination, destination + new_span);
    uint64_t cursor = address;
    int64_t status = 0;
    while (cursor < address + span) {
        pacha_vm_mapping_info_t record;
        if (!vm_query(cursor, &record) || record.start > cursor) {
            status = (int64_t)PACHA_SYSCALL_ERR_INVALID;
            break;
        }
        const uint64_t end = record.start + record.size < address + span ?
            record.start + record.size : address + span;
        const uint64_t length = end - cursor;
        const uint64_t moved_length = end == address + span ? length + growth : length;
        const int64_t moved = native_mremap(cursor, length, moved_length, MAYMOVE | FIXED,
            destination + (cursor - address));
        if (moved < 4096) {
            status = moved;
            break;
        }
        cursor = end;
    }
    if (status) {
        /* Put the moved pieces back where they were; their holes are free. */
        uint64_t back = address;
        while (back < cursor) {
            pacha_vm_mapping_info_t record;
            const uint64_t at = destination + (back - address);
            if (!vm_query(at, &record) || record.start > at ||
                native_mremap(at, record.start + record.size - at, record.start + record.size - at,
                    MAYMOVE | FIXED, back) < 4096) {
                /* The guest's memory would be left torn apart. */
                (void)pacha_native_syscall_retry6(PACHAOS_SYSCALL_PROCESS_EXIT, 127, 0, 0, 0, 0, 0);
                __builtin_trap();
            }
            back += record.start + record.size - at;
        }
        (void)pacha_native_syscall_retry6(PACHAOS_SYSCALL_MUNMAP, destination, new_span,
            0, 0, 0, 0);
        return status;
    }
    return (int64_t)destination;
}

static int64_t guest_mremap_locked(uint64_t address, uint64_t size, uint64_t new_size,
    uint64_t flags, uint64_t target)
{
    const uint64_t span = page_span(size), new_span = page_span(new_size);
    if (!span || !new_span) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    uint64_t rwx_start, rwx_end;
    if (rwx_find_locked(address, &rwx_start, &rwx_end)) {
        /* Linux moves one VMA, so the whole source is RWX. It moves as RW
         * and stays RWX where it lands; execution is granted again page by
         * page there. Forgetting the source and adding the target can each
         * take a slot. */
        if (address + span > rwx_end) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
        if (rwx_count + 2u > RWX_SLOTS) return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
        const int64_t writable = rwx_make_writable_locked(address, address + span);
        if (writable) return writable;
        const int64_t result = rwx_mremap_locked(address, span, new_span, flags, target);
        if (result < 4096) return result;
        rwx_forget_locked(address, address + span);
        rwx_add_locked((uint64_t)result, (uint64_t)result + new_span);
        return result;
    }
    /* Moved code meets new neighbours: it stops being executable for the
     * move and is granted again where it lands (one VMA, as mremap needs). */
    if (target && !rwx_forget_room_locked(target, target + new_span))
        return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    pacha_vm_mapping_info_t source;
    const int executable = vm_query(address, &source) && source.start <= address &&
        address - source.start < source.size && (source.prot & PACHAOS_PROT_EXEC);
    if (executable) {
        const int64_t dropped = native_mprotect(address, span,
            source.prot & ~(uint64_t)PACHAOS_PROT_EXEC);
        if (dropped) return dropped;
    }
    const int64_t result = pacha_native_syscall_retry6(PACHA_VM_SYSCALL_MREMAP, address, size,
        new_size, flags, target, 0).status;
    /* A FIXED target replaced whatever was there. */
    if (result >= 4096 && target) rwx_forget_locked(target, target + new_span);
    if (executable) {
        /* A refused grant leaves the moved range unexecutable; the move
         * itself happened, so its result stands. */
        const uint64_t at = result >= 4096 ? (uint64_t)result : address;
        (void)lpr_isolation_exec_protect(at, result >= 4096 ? new_span : span,
            source.prot, native_mprotect);
    }
    return result;
}

int64_t lpr_guest_vm_mremap(uint64_t address, uint64_t size, uint64_t new_size,
    uint64_t flags, uint64_t target)
{
    if (!guest_span_ok(address, size)) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    if (target && !guest_span_ok(target, new_size)) return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    lpr_state_lock(&rwx_lock);
    const int64_t result = guest_mremap_locked(address, size, new_size, flags, target);
    lpr_state_unlock(&rwx_lock);
    return result;
}

int64_t lpr_isolation_protect(uint64_t start, uint64_t size, uint64_t prot,
    int64_t (*protect)(uint64_t, uint64_t, uint64_t))
{
    /* Runtime-private memory never holds guest code. */
    if (lpr_isolation_in_window(start, size))
        return prot & PACHAOS_PROT_EXEC ? lpr_isolation_exec_protect(start, size, prot, protect) :
            protect(start, size, prot);
    const uint64_t span = page_span(size);
    if (!span || start > UINT64_MAX - span) return protect(start, size, prot);
    const uint64_t end = start + span;
    lpr_state_lock(&rwx_lock);
    int64_t status;
    if (is_rwx(prot)) {
        /* Natively RW: execution is granted on the first instruction fetch.
         * Shared memory is refused as for RX. */
        if (!guest_span_ok(start, size)) status = -LPR_LINUX_ENOMEM;
        else if (!rwx_add_room_locked(start, end)) status = (int64_t)PACHA_SYSCALL_ERR_ALLOC;
        else if (!range_is_private(start, end)) status = -LPR_LINUX_EACCES;
        else {
            status = protect(start, size, prot & ~(uint64_t)PACHAOS_PROT_EXEC);
            if (!status) rwx_add_locked(start, end);
        }
    } else if (!rwx_forget_room_locked(start, end)) {
        status = (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    } else {
        /* RWX pages that already run are RX: make them RW first, so the
         * rewrite before the scan never writes an unwritable page. */
        status = prot & PACHAOS_PROT_EXEC ? rwx_make_writable_locked(start, end) : 0;
        if (!status)
            status = prot & PACHAOS_PROT_EXEC ? lpr_isolation_exec_protect(start, size, prot, protect) :
                protect(start, size, prot);
        if (!status) rwx_forget_locked(start, end);
    }
    lpr_state_unlock(&rwx_lock);
    return status;
}

int lpr_isolation_rwx_fault(uint64_t vector, uint64_t error_code, uint64_t address,
    int guest)
{
    enum { PF_WRITE = 1u << 1, PF_RESERVED = 1u << 3, PF_FETCH = 1u << 4, PF_PKEY = 1u << 5 };
    if (vector != 14 || (error_code & (PF_RESERVED | PF_PKEY | PACHA_FAULT_ERROR_SOFTWARE_MASK)))
        return 0;
    const int fetch = (error_code & PF_FETCH) != 0;
    /* The runtime never runs guest code; it writes guest memory. */
    if (fetch ? !guest : !(error_code & PF_WRITE)) return 0;
    if (!__atomic_load_n(&rwx_count, __ATOMIC_ACQUIRE)) return 0;
    const uint64_t page = address & ~UINT64_C(4095);
    int handled = 0;
    lpr_state_lock(&rwx_lock);
    uint64_t start, end;
    pacha_vm_mapping_info_t record;
    if (rwx_find_locked(page, &start, &end) && vm_query(page, &record) &&
        record.start <= page && page - record.start < record.size) {
        /* Another thread may have switched the page already: then the
         * access is simply retried. A refused grant (a WRPKRU encoding in
         * the page or across its executable neighbours) is a SIGSEGV. */
        if (fetch)
            handled = (record.prot & PACHAOS_PROT_EXEC) ||
                lpr_isolation_exec_protect(page, 4096, PACHAOS_PROT_READ | PACHAOS_PROT_EXEC,
                    native_mprotect) == 0;
        else
            handled = (record.prot & PACHAOS_PROT_WRITE) ||
                native_mprotect(page, 4096, PACHAOS_PROT_READ | PACHAOS_PROT_WRITE) == 0;
    }
    lpr_state_unlock(&rwx_lock);
    return handled;
}

void lpr_isolation_rwx_writable(uint64_t address, uint64_t size)
{
    if (!__atomic_load_n(&rwx_count, __ATOMIC_ACQUIRE)) return;
    lpr_state_lock(&rwx_lock);
    uint64_t start, end;
    if (!size) {
        /* An unknown length: the whole range that holds the pointer. */
        if (rwx_find_locked(address, &start, &end))
            (void)rwx_make_writable_locked(start, end);
    } else {
        const uint64_t first = address & ~UINT64_C(4095);
        const uint64_t last = address > UINT64_MAX - size ? UINT64_MAX : address + size;
        (void)rwx_make_writable_locked(first, page_span(last) ? page_span(last) : UINT64_MAX);
    }
    lpr_state_unlock(&rwx_lock);
}

void lpr_isolation_rwx_view(pacha_vm_mapping_info_t *record, uint64_t cursor)
{
    lpr_state_lock(&rwx_lock);
    const uint64_t start = record->start > cursor ? record->start : cursor;
    const uint64_t end = record->start + record->size;
    const uint32_t i = rwx_after_locked(start);
    if (i < rwx_count && rwx_range[i].start <= start) {
        record->prot |= PACHAOS_PROT_WRITE | PACHAOS_PROT_EXEC;
        if (rwx_range[i].end < end) record->size = rwx_range[i].end - record->start;
    } else if (i < rwx_count && rwx_range[i].start < end) {
        record->size = rwx_range[i].start - record->start;
    }
    lpr_state_unlock(&rwx_lock);
}

void lpr_isolation_rwx_fork_lock(void) { lpr_state_lock(&rwx_lock); }
void lpr_isolation_rwx_fork_unlock(void) { lpr_state_unlock(&rwx_lock); }
void lpr_isolation_rwx_fork_child(void) { rwx_lock = 0; }

/* The image's end as linked; filed reserved the window from its page end. */
extern char _end[] __attribute__((visibility("hidden")));

enum { LPR_ISOLATION_FREE_SLOTS = 1024 };

/* VA bookkeeping of the window. Mapping state lives in the kernel; this only
 * says which window pages are currently a PROT_NONE reservation. A fork child
 * inherits it with the copied address space; threads take window_lock. */
static volatile uint32_t window_lock;
static uint64_t window_next;
static struct { uint64_t start, size; } window_free[LPR_ISOLATION_FREE_SLOTS];
static uint32_t window_free_count;

#define page_align page_span

static uint64_t key_flags(void)
{
    return (uint64_t)LPR_ISOLATION_PKEY << PACHA_PROCESS_MAP_PKEY_SHIFT;
}

static uint64_t window_take_locked(uint64_t size)
{
    for (uint32_t i = 0; i < window_free_count; ++i) {
        if (window_free[i].size < size) continue;
        const uint64_t start = window_free[i].start;
        window_free[i].start += size;
        window_free[i].size -= size;
        if (!window_free[i].size) {
            for (uint32_t j = i + 1; j < window_free_count; ++j) window_free[j - 1] = window_free[j];
            --window_free_count;
        }
        return start;
    }
    if (!window_next) window_next = page_align((uint64_t)(uintptr_t)_end);
    if (size > LPR_ISOLATION_WINDOW_END - window_next) return 0;
    const uint64_t start = window_next;
    window_next += size;
    return start;
}

/* Losing a range when the table is full only wastes window VA: the pages
 * stay reserved, so no hole appears. */
static void window_give_locked(uint64_t start, uint64_t size)
{
    uint32_t at = 0;
    while (at < window_free_count && window_free[at].start < start) ++at;
    if (at > 0 && window_free[at - 1].start + window_free[at - 1].size == start) {
        window_free[at - 1].size += size;
        if (at < window_free_count && start + size == window_free[at].start) {
            window_free[at - 1].size += window_free[at].size;
            for (uint32_t j = at + 1; j < window_free_count; ++j) window_free[j - 1] = window_free[j];
            --window_free_count;
        }
        return;
    }
    if (at < window_free_count && start + size == window_free[at].start) {
        window_free[at].start = start;
        window_free[at].size += size;
        return;
    }
    if (window_free_count == LPR_ISOLATION_FREE_SLOTS) return;
    for (uint32_t j = window_free_count; j > at; --j) window_free[j] = window_free[j - 1];
    window_free[at].start = start;
    window_free[at].size = size;
    ++window_free_count;
}

static int64_t native_mmap(uint64_t fd, uint64_t address, uint64_t size,
    uint64_t prot, uint64_t flags, uint64_t offset)
{
    return pacha_native_syscall_retry6(PACHAOS_SYSCALL_MMAP, fd, address, size,
        prot, flags, offset).status;
}

int64_t lpr_isolation_private_map(uint64_t fd, uint64_t size, uint64_t prot,
    uint64_t flags, uint64_t offset)
{
    size = page_align(size);
    if (!size) return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    lpr_state_lock(&window_lock);
    const uint64_t address = window_take_locked(size);
    lpr_state_unlock(&window_lock);
    if (!address) return (int64_t)PACHA_SYSCALL_ERR_ALLOC;
    /* FIXED replaces the reservation in one kernel transaction; a failure
     * leaves it in place, so the VA simply returns to the free list. */
    const uint64_t placement = (flags & ~(uint64_t)(PACHAOS_MMAP_FIXED |
        PACHAOS_MMAP_FIXED_NOREPLACE | PACHA_PROCESS_MAP_PKEY_MASK)) |
        PACHAOS_MMAP_FIXED | key_flags();
    const int64_t mapped = native_mmap(fd, address, size, prot, placement, offset);
    if ((uint64_t)mapped != address) {
        lpr_state_lock(&window_lock);
        window_give_locked(address, size);
        lpr_state_unlock(&window_lock);
        return mapped < 4096 ? mapped : (int64_t)PACHA_SYSCALL_ERR_INVALID;
    }
    return mapped;
}

int64_t lpr_isolation_private_unmap(uint64_t address, uint64_t size)
{
    size = page_align(size);
    if (!size || (address & 4095u) || !lpr_isolation_in_window(address, size) ||
        address < page_align((uint64_t)(uintptr_t)_end))
        return (int64_t)PACHA_SYSCALL_ERR_INVALID;
    const int64_t reserved = native_mmap(0, address, size, 0,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS | PACHAOS_MMAP_NORESERVE |
        PACHAOS_MMAP_FIXED | key_flags(), 0);
    if ((uint64_t)reserved != address) return reserved < 4096 ? reserved : (int64_t)PACHA_SYSCALL_ERR_INVALID;
    lpr_state_lock(&window_lock);
    window_give_locked(address, size);
    lpr_state_unlock(&window_lock);
    return 0;
}

/* ISOLATION.md "Guest pointers". Arguments that are always a guest pointer
 * (or NULL), by Linux x86-64 number, for the calls the runtime implements;
 * bit i is argument i. A start pointer in the guest range is enough: the
 * PROT_NONE guard above it stops every linear access, by the runtime or the
 * kernel, before the window. Nested pointers are checked where they are read. */
#define P(...) (0 __VA_OPT__(| lpr_isolation_bits(__VA_ARGS__)))
#define lpr_isolation_bits(...) LPR_ISOLATION_BITS_N(__VA_ARGS__, 6, 5, 4, 3, 2, 1)(__VA_ARGS__)
#define LPR_ISOLATION_BITS_N(_1, _2, _3, _4, _5, _6, n, ...) LPR_ISOLATION_BITS_##n
#define LPR_ISOLATION_BITS_1(a) (1u << (a))
#define LPR_ISOLATION_BITS_2(a, b) (1u << (a) | 1u << (b))
#define LPR_ISOLATION_BITS_3(a, b, c) (1u << (a) | 1u << (b) | 1u << (c))
#define LPR_ISOLATION_BITS_4(a, b, c, d) (1u << (a) | 1u << (b) | 1u << (c) | 1u << (d))
#define LPR_ISOLATION_BITS_5(a, b, c, d, e) \
    (1u << (a) | 1u << (b) | 1u << (c) | 1u << (d) | 1u << (e))
static const uint8_t pointer_args[440] = {
    [0] = P(1), [1] = P(1), [2] = P(0), [4] = P(0, 1), [5] = P(1), [6] = P(0, 1),
    [7] = P(0), [13] = P(1, 2), [14] = P(1, 2), [17] = P(1), [18] = P(1),
    [19] = P(1), [20] = P(1), [21] = P(0), [22] = P(0), [23] = P(1, 2, 3, 4),
    [35] = P(0, 1), [36] = P(1), [38] = P(1, 2), [42] = P(1), [43] = P(1, 2),
    [44] = P(1, 4), [45] = P(1, 4, 5), [46] = P(1), [47] = P(1), [49] = P(1),
    [51] = P(1, 2), [52] = P(1, 2), [53] = P(3), [54] = P(3), [55] = P(3, 4),
    [59] = P(0, 1, 2), [61] = P(1, 3), [63] = P(0), [79] = P(0), [80] = P(0),
    [82] = P(0, 1), [83] = P(0), [84] = P(0), [86] = P(0, 1), [87] = P(0),
    [88] = P(0, 1), [89] = P(0, 1), [90] = P(0), [92] = P(0), [94] = P(0),
    [96] = P(0, 1), [97] = P(1), [98] = P(1), [115] = P(1), [116] = P(1), [118] = P(0, 1, 2),
    [120] = P(0, 1, 2), [125] = P(0, 1), [126] = P(0, 1), [127] = P(0),
    [128] = P(0, 1, 2), [130] = P(0), [131] = P(0, 1), [137] = P(0, 1),
    [138] = P(1), [142] = P(1), [143] = P(1), [144] = P(2), [160] = P(1),
    [165] = P(0, 1, 2, 4), [188] = P(0, 1, 2), [189] = P(0, 1, 2), [190] = P(1, 2),
    [191] = P(0, 1, 2), [192] = P(0, 1, 2), [193] = P(1, 2), [194] = P(0, 1),
    [195] = P(0, 1), [196] = P(1), [197] = P(0, 1), [198] = P(0, 1), [199] = P(1),
    [201] = P(0), [202] = P(0), [204] = P(2), [217] = P(1), [218] = P(0),
    [228] = P(1), [229] = P(1), [230] = P(2, 3), [232] = P(1), [233] = P(3),
    [247] = P(2, 4), [254] = P(1), [257] = P(1), [258] = P(1), [259] = P(1),
    [260] = P(1), [262] = P(1, 2), [263] = P(1), [264] = P(1, 3), [265] = P(1, 3),
    [266] = P(0, 2), [267] = P(1, 2), [268] = P(1), [269] = P(1),
    [270] = P(1, 2, 3, 4, 5), [271] = P(0, 2, 3), [280] = P(1, 2), [281] = P(1, 4),
    [286] = P(2, 3), [287] = P(1), [288] = P(1, 2), [289] = P(1), [293] = P(0),
    [299] = P(1, 4), [302] = P(2, 3), [307] = P(1), [318] = P(0), [319] = P(0),
    [332] = P(1, 4), [439] = P(1),
};
#undef P

static int guest_pointer_ok(uint64_t pointer)
{
    return pointer < LPR_ISOLATION_GUEST_END;
}

/* Arguments that are pointers only for some flags or operations. */
static int conditional_pointers_ok(uint64_t nr, const uint64_t args[6])
{
    switch (nr) {
    case 16: /* ioctl */
    case 72: /* fcntl: integer arguments never reach the guest range's end */
        return guest_pointer_ok(args[2]);
    case 56: /* clone */
        return guest_pointer_ok(args[1]) &&
            (!(args[0] & 0x00100000u) || guest_pointer_ok(args[2])) &&
            (!(args[0] & 0x01200000u) || guest_pointer_ok(args[3]));
    case 158: /* arch_prctl ARCH_GET_FS, ARCH_GET_GS */
        return (args[0] != 0x1003u && args[0] != 0x1004u) || guest_pointer_ok(args[1]);
    case 202: { /* futex */
        const uint64_t op = args[1] & 0x7fu;
        const int timeout = op == 0 || op == 6 || op == 9 || op == 11 || op == 13;
        const int second = op == 3 || op == 4 || op == 5 || op == 11 || op == 12;
        return (!timeout || guest_pointer_ok(args[3])) && (!second || guest_pointer_ok(args[4]));
    }
    case 157: /* prctl: the options whose second argument is a guest pointer */
        if (args[0] == 2u || args[0] == 15u || args[0] == 16u || args[0] == 37u ||
            args[0] == 40u)
            return guest_pointer_ok(args[1]);
        if (args[0] == PACHA_PR_EXEC_LPR)
            return guest_pointer_ok(args[1]) && guest_pointer_ok(args[2]) &&
                guest_pointer_ok(args[3]) && guest_pointer_ok(args[4]);
        return 1;
    default:
        return 1;
    }
}

int64_t lpr_isolation_admit(uint64_t nr, const uint64_t args[6])
{
    if (nr < sizeof(pointer_args)) {
        for (unsigned i = 0; i < 6; ++i)
            if ((pointer_args[nr] & (1u << i)) && !guest_pointer_ok(args[i]))
                return -LPR_LINUX_EFAULT;
    }
    if (!conditional_pointers_ok(nr, args)) return -LPR_LINUX_EFAULT;
    /* The kernel may write through any of them, and it does not take the
     * fault that would switch RWX memory to RW (ISOLATION.md "RWX memory").
     * An ioctl or fcntl integer that happens to name RWX memory only costs
     * a switch. */
    if (__atomic_load_n(&rwx_count, __ATOMIC_ACQUIRE)) {
        if (nr < sizeof(pointer_args))
            for (unsigned i = 0; i < 6; ++i)
                if ((pointer_args[nr] & (1u << i)) && args[i]) lpr_isolation_rwx_writable(args[i], 0);
        if ((nr == 16 || nr == 72) && args[2]) lpr_isolation_rwx_writable(args[2], 0);
    }
    switch (nr) {
    case LPR_LINUX_SYS_MUNMAP:
        /* Linux: EINVAL for a range outside the address space. */
        return guest_span_ok(args[0], args[1]) ? 0 : -LPR_LINUX_EINVAL;
    case LPR_LINUX_SYS_MREMAP:
        if (!guest_span_ok(args[0], args[1])) return -LPR_LINUX_EFAULT;
        /* MREMAP_FIXED (2): the target must be guest memory as well. */
        if ((args[3] & 2u) && !guest_span_ok(args[4], args[2])) return -LPR_LINUX_EINVAL;
        return 0;
    case LPR_LINUX_SYS_MPROTECT:
    case LPR_LINUX_SYS_MSYNC:
    case LPR_LINUX_SYS_MADVISE:
    case LPR_LINUX_SYS_MLOCK:
    case LPR_LINUX_SYS_MUNLOCK:
    case LPR_ISOLATION_SYS_MLOCK2:
    case LPR_ISOLATION_SYS_MBIND:
    case LPR_ISOLATION_SYS_REMAP_FILE_PAGES:
        /* Linux: ENOMEM for pages outside the address space. A zero length
         * names no page and keeps the handler's own result. */
        return !args[1] || guest_span_ok(args[0] & ~UINT64_C(4095), args[1] + (args[0] & 4095u)) ?
            0 : -LPR_LINUX_ENOMEM;
    case LPR_LINUX_SYS_MINCORE:
        if (args[1] && !guest_span_ok(args[0] & ~UINT64_C(4095), args[1] + (args[0] & 4095u)))
            return -LPR_LINUX_ENOMEM;
        return lpr_guest_range_ok(args[2], page_span(args[1]) / 4096u) ? 0 : -LPR_LINUX_EFAULT;
    case LPR_ISOLATION_SYS_PKEY_ALLOC:
        /* The guest can never execute WRPKRU, so no key is usable. */
        return -LPR_LINUX_ENOSPC;
    case LPR_ISOLATION_SYS_PKEY_FREE:
        return -LPR_LINUX_EINVAL;
    default:
        return 0;
    }
}

/* ISOLATION.md "Guest executable memory". */

static int contains_wrpkru(const uint8_t *bytes, uint64_t size)
{
    for (uint64_t i = 0; i + 3u <= size; ++i)
        if (bytes[i] == 0x0f && bytes[i + 1u] == 0x01 && bytes[i + 2u] == 0xef) return 1;
    return 0;
}

/* An instruction can span a page boundary only into an executable page, so
 * two adjacent executable ranges form one byte stream. */
static int junction_has_wrpkru(uint64_t start, uint64_t end)
{
    pacha_vm_mapping_info_t below, above;
    uint8_t joined[4];
    if (start >= LPR_LOW_USER_MIN_VA + 2u && vm_query(start - 2u, &below) &&
        below.start <= start - 2u && below.start + below.size >= start &&
        (below.prot & PACHAOS_PROT_EXEC)) {
        const volatile uint8_t *at = (const volatile uint8_t *)(uintptr_t)(start - 2u);
        for (unsigned i = 0; i < 4; ++i) joined[i] = at[i];
        if (contains_wrpkru(joined, 4)) return 1;
    }
    if (vm_query(end, &above) && above.start == end && (above.prot & PACHAOS_PROT_EXEC)) {
        const volatile uint8_t *at = (const volatile uint8_t *)(uintptr_t)(end - 2u);
        for (unsigned i = 0; i < 4; ++i) joined[i] = at[i];
        if (contains_wrpkru(joined, 4)) return 1;
    }
    return 0;
}

int64_t lpr_isolation_exec_protect(uint64_t start, uint64_t size, uint64_t prot,
    int64_t (*protect)(uint64_t, uint64_t, uint64_t))
{
    if (!(prot & PACHAOS_PROT_EXEC)) return protect(start, size, prot);
    /* Natively never W and X together; RWX is lpr_isolation_protect's. */
    if (prot & PACHAOS_PROT_WRITE) return -LPR_LINUX_EACCES;
    if (!size || !guest_span_ok(start, size)) return -LPR_LINUX_ENOMEM;
    const uint64_t end = start + size;
    /* Only private memory: another mapping of a shared object could write
     * the bytes after the scan. A private file mapping of an executable is a
     * copy-on-write view of filed's immutable pager snapshot. */
    int writable = 0;
    for (uint64_t cursor = start; cursor < end;) {
        pacha_vm_mapping_info_t record;
        if (!vm_query(cursor, &record) || record.start > cursor ||
            record.start + record.size <= cursor)
            return -LPR_LINUX_ENOMEM;
        if (record.flags & PACHAOS_MMAP_SHARED) return -LPR_LINUX_EACCES;
        if (record.prot & PACHAOS_PROT_WRITE) writable = 1;
        cursor = record.start + record.size;
    }
    uint8_t *bytes = (uint8_t *)(uintptr_t)start;
    if (writable) {
        /* Rewrite while the runtime can still write, then make the range
         * unwritable before the scan that decides: the guest may write it
         * until then. A range that is already unwritable cannot change and
         * keeps executing (an mprotect of live code to the same RX). */
        uint64_t rewritten = 0;
        if (lpr_patch_scan_wrpkru(bytes, size, &rewritten) < 0) return -LPR_LINUX_ENOMEM;
        const int64_t status = protect(start, size, PACHAOS_PROT_READ);
        if (status) return status;
    }
    if (contains_wrpkru(bytes, size) || junction_has_wrpkru(start, end))
        return -LPR_LINUX_EACCES;
    return protect(start, size, prot);
}
/* Nested guest pointers (ISOLATION.md "Guest pointers"). */
enum {
    NESTED_UIO_MAXIOV = 1024,
    NESTED_STACK_BYTES = 8192,
    NESTED_SYS_READV = 19, NESTED_SYS_WRITEV = 20,
    NESTED_SYS_SENDMSG = 46, NESTED_SYS_RECVMSG = 47,
    NESTED_SYS_RECVMMSG = 299, NESTED_SYS_SENDMMSG = 307,
    NESTED_EMSGSIZE = 90,
};
struct nested_iovec { uint64_t base, length; };
struct nested_msghdr {
    uint64_t name;
    uint32_t name_length, pad0;
    uint64_t vectors, vector_count, control, control_length;
    uint32_t flags, pad1;
};
struct nested_mmsghdr { struct nested_msghdr header; uint32_t length, pad0; };
_Static_assert(sizeof(struct nested_iovec) == 16, "Linux x86-64 iovec");
_Static_assert(sizeof(struct nested_msghdr) == 56, "Linux x86-64 msghdr");
_Static_assert(sizeof(struct nested_mmsghdr) == 64, "Linux x86-64 mmsghdr");

/* Copies count guest iovecs once; every base in the copy names guest memory. */
static int64_t nested_copy_iov(uint64_t raw, uint64_t count, struct nested_iovec *out)
{
    if (!count) return 0;
    if (!lpr_guest_range_ok(raw, count * sizeof(*out))) return -LPR_LINUX_EFAULT;
    lpr_memcpy(out, (const void *)(uintptr_t)raw, (size_t)(count * sizeof(*out)));
    for (uint64_t i = 0; i < count; ++i)
        if (!lpr_guest_range_ok(out[i].base, out[i].length)) return -LPR_LINUX_EFAULT;
    for (uint64_t i = 0; i < count; ++i)
        if (out[i].length) lpr_isolation_rwx_writable(out[i].base, out[i].length);
    return 0;
}

/* Checks a copied msghdr; its vectors are copied to `vectors` (room for
 * `room` entries) and the copy points at them. */
static int64_t nested_prepare_msghdr(struct nested_msghdr *message,
    struct nested_iovec *vectors, uint64_t room)
{
    if (message->vector_count > NESTED_UIO_MAXIOV) return -NESTED_EMSGSIZE;
    if (message->vector_count > room) return -LPR_LINUX_EFAULT;
    if (message->name && !lpr_guest_range_ok(message->name, message->name_length))
        return -LPR_LINUX_EFAULT;
    if (message->control && !lpr_guest_range_ok(message->control, message->control_length))
        return -LPR_LINUX_EFAULT;
    if (!message->control && message->control_length) return -LPR_LINUX_EFAULT;
    if (message->name) lpr_isolation_rwx_writable(message->name, message->name_length);
    if (message->control) lpr_isolation_rwx_writable(message->control, message->control_length);
    const int64_t status = nested_copy_iov(message->vectors, message->vector_count, vectors);
    if (status) return status;
    message->vectors = (uint64_t)(uintptr_t)vectors;
    return 0;
}

/* recvmsg's outputs inside the msghdr. */
static void nested_write_back(uint64_t raw, const struct nested_msghdr *message)
{
    struct nested_msghdr *guest = (void *)(uintptr_t)raw;
    guest->name_length = message->name_length;
    guest->control_length = message->control_length;
    guest->flags = message->flags;
}

__attribute__((noinline)) static int64_t nested_mmsg(void *frame, uint64_t nr, const uint64_t args[6],
    lpr_isolation_dispatch_fn dispatch)
{
    const uint64_t raw = args[1], count = args[2];
    if (count > NESTED_UIO_MAXIOV) return -LPR_LINUX_EINVAL;
    if (!count) return dispatch(frame, nr, args[0], raw, 0, args[3], args[4], args[5]);
    if (!lpr_guest_range_ok(raw, count * sizeof(struct nested_mmsghdr))) return -LPR_LINUX_EFAULT;
    /* Size the vector area from the guest's counts; the copy below is
     * checked against it, so a concurrent change only fails the call. */
    const struct nested_mmsghdr *guest = (const void *)(uintptr_t)raw;
    uint64_t vectors = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t n = __atomic_load_n(&guest[i].header.vector_count, __ATOMIC_RELAXED);
        if (n > NESTED_UIO_MAXIOV) return -NESTED_EMSGSIZE;
        vectors += n;
    }
    const uint64_t bytes = count * sizeof(struct nested_mmsghdr) +
        vectors * sizeof(struct nested_iovec);
    _Alignas(16) unsigned char stack[NESTED_STACK_BYTES];
    unsigned char *area = stack;
    uint64_t mapped = 0;
    if (bytes > sizeof(stack)) {
        mapped = page_span(bytes);
        const int64_t address = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, 0, 0, mapped,
            PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
            PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
        if (address < 4096) return -LPR_LINUX_ENOMEM;
        area = (unsigned char *)(uintptr_t)address;
    }
    struct nested_mmsghdr *copy = (void *)area;
    struct nested_iovec *next = (void *)(area + count * sizeof(*copy));
    lpr_memcpy(copy, guest, (size_t)(count * sizeof(*copy)));
    /* Linux handles the messages before a bad one and returns their count;
     * the bad one's error is returned only when it is the first. */
    int64_t result = 0;
    uint64_t usable = 0;
    for (; usable < count; ++usable) {
        result = nested_prepare_msghdr(&copy[usable].header, next, vectors);
        if (result) break;
        vectors -= copy[usable].header.vector_count;
        next += copy[usable].header.vector_count;
    }
    if (usable) {
        result = dispatch(frame, nr, args[0], (uint64_t)(uintptr_t)copy, usable,
            args[3], args[4], args[5]);
        for (uint64_t i = 0; result > 0 && i < (uint64_t)result; ++i) {
            struct nested_mmsghdr *out = (void *)(uintptr_t)(raw + i * sizeof(*out));
            out->length = copy[i].length;
            if (nr == NESTED_SYS_RECVMMSG) nested_write_back((uint64_t)(uintptr_t)&out->header,
                &copy[i].header);
        }
    }
    if (mapped) (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, (uint64_t)(uintptr_t)area, mapped);
    return result;
}

int lpr_isolation_dispatch_nested(void *frame, uint64_t nr, const uint64_t args[6],
    lpr_isolation_dispatch_fn dispatch, int64_t *result)
{
    /* One array for either case: the entry stack is shared with the handler. */
    struct nested_iovec vectors[NESTED_UIO_MAXIOV];
    switch (nr) {
    case NESTED_SYS_READV:
    case NESTED_SYS_WRITEV: {
        if (args[2] > NESTED_UIO_MAXIOV) { *result = -LPR_LINUX_EINVAL; return 1; }
        int64_t status = nested_copy_iov(args[1], args[2], vectors);
        *result = status ? status : dispatch(frame, nr, args[0],
            args[2] ? (uint64_t)(uintptr_t)vectors : args[1], args[2],
            args[3], args[4], args[5]);
        return 1;
    }
    case NESTED_SYS_SENDMSG:
    case NESTED_SYS_RECVMSG: {
        if (!lpr_guest_range_ok(args[1], sizeof(struct nested_msghdr)) || !args[1]) {
            *result = -LPR_LINUX_EFAULT;
            return 1;
        }
        struct nested_msghdr message;
        lpr_memcpy(&message, (const void *)(uintptr_t)args[1], sizeof(message));
        int64_t status = nested_prepare_msghdr(&message, vectors, NESTED_UIO_MAXIOV);
        if (!status) {
            status = dispatch(frame, nr, args[0], (uint64_t)(uintptr_t)&message,
                args[2], args[3], args[4], args[5]);
            if (status >= 0 && nr == NESTED_SYS_RECVMSG) nested_write_back(args[1], &message);
        }
        *result = status;
        return 1;
    }
    case NESTED_SYS_RECVMMSG:
    case NESTED_SYS_SENDMMSG:
        *result = nested_mmsg(frame, nr, args, dispatch);
        return 1;
    default:
        return 0;
    }
}
#endif
