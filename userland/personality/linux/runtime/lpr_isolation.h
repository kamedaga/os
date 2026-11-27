/* SPDX-License-Identifier: MIT */
#ifndef LPR_ISOLATION_H
#define LPR_ISOLATION_H
/* The isolated runtime's address-space rules (ISOLATION.md). */
#include <personality/lpr_image_abi.h>

#if defined(LPR_ISOLATED) && LPR_ISOLATED
#define LPR_ISOLATION_ENABLED 1
#else
#define LPR_ISOLATION_ENABLED 0
#endif

#ifndef __ASSEMBLER__
#include <stdint.h>

/* A guest pointer may name [ptr, ptr + bytes) only inside the guest range.
 * Lengths up to LPR_ISOLATION_GUARD_SIZE need no further check for linear
 * accesses; the unisolated runtime only rejects the low guard and
 * non-canonical ranges. NULL with bytes == 0 is accepted. */
static inline int lpr_guest_range_ok(uint64_t ptr, uint64_t bytes)
{
    if (bytes == 0) return 1;
    if (ptr > UINT64_MAX - (bytes - 1u)) return 0;
#if LPR_ISOLATION_ENABLED
    return ptr >= LPR_LOW_USER_MIN_VA && ptr + (bytes - 1u) < LPR_ISOLATION_GUEST_END;
#else
    return ptr >= 4096u && ptr + (bytes - 1u) < LPR_ISOLATION_USER_TOP_VA;
#endif
}

#if LPR_ISOLATION_ENABLED
/* Every runtime-private native mapping lives in the window with the
 * runtime's key. These replace pieces of the PROT_NONE reservation filed
 * left after the image, and give them back to it, so the window never has a
 * hole the kernel could place a guest mapping in. Results follow the native
 * syscalls: a mapped address, or a status below 4096. */
int64_t lpr_isolation_private_map(uint64_t fd, uint64_t size, uint64_t prot,
    uint64_t flags, uint64_t offset);
int64_t lpr_isolation_private_unmap(uint64_t address, uint64_t size);
/* Linux x86-64 numbers that the shared header does not name. */
enum {
    LPR_ISOLATION_SYS_REMAP_FILE_PAGES = 216,
    LPR_ISOLATION_SYS_MBIND = 237,
    LPR_ISOLATION_SYS_MLOCK2 = 325,
    LPR_ISOLATION_SYS_PKEY_MPROTECT = 329,
    LPR_ISOLATION_SYS_PKEY_ALLOC = 330,
    LPR_ISOLATION_SYS_PKEY_FREE = 331,
};
/* Checks the guest address arguments of nr before dispatch: 0, or the
 * negative Linux errno the call returns. Ranges outside the guest range are
 * outside this process's address space as Linux would see it. */
int64_t lpr_isolation_admit(uint64_t nr, const uint64_t args[6]);
/* Sets [start, start + size) to the native `prot` through `protect` (a native
 * MPROTECT returning a kernel status), with the VM lock held. Executable
 * protection is granted only to private, unwritable memory without a WRPKRU
 * encoding, also across a boundary with adjacent executable memory; the
 * confirmed ADD form is rewritten first. 0, the kernel status of a failed
 * `protect` (so callers can still split a multi-VMA range), or a negative
 * Linux errno for a refusal. */
int64_t lpr_isolation_exec_protect(uint64_t start, uint64_t size, uint64_t prot,
    int64_t (*protect)(uint64_t, uint64_t, uint64_t));
/* ISOLATION.md "RWX memory". Every native MPROTECT goes through this: RWX
 * guest memory is recorded and made natively RW; anything else forgets the
 * range and grants execution through lpr_isolation_exec_protect. Results as
 * there. */
int64_t lpr_isolation_protect(uint64_t start, uint64_t size, uint64_t prot,
    int64_t (*protect)(uint64_t, uint64_t, uint64_t));
/* A native MUNMAP of guest memory that keeps the RWX table in step. */
int64_t lpr_isolation_guest_munmap(uint64_t address, uint64_t size);
/* 1 when the fault is an instruction fetch (guest only) or a write on a
 * page of RWX memory, now switched to RX or RW: the access is retried. */
int lpr_isolation_rwx_fault(uint64_t vector, uint64_t error_code, uint64_t address,
    int guest);
/* Makes RWX memory in [address, address + size) RW before the kernel may
 * write it for a syscall; size 0 means the whole RWX range at address. */
void lpr_isolation_rwx_writable(uint64_t address, uint64_t size);
/* /proc/self/maps: `record` (from VM QUERY at cursor) shows RWX memory as
 * such; its size is cut where RWX memory starts or ends. */
struct pacha_vm_mapping_info;
void lpr_isolation_rwx_view(struct pacha_vm_mapping_info *record, uint64_t cursor);
void lpr_isolation_rwx_fork_lock(void);
void lpr_isolation_rwx_fork_unlock(void);
void lpr_isolation_rwx_fork_child(void);
/* ISOLATION.md "Guest pointers": for the calls whose arguments hold nested
 * guest pointers (readv, writev, sendmsg, recvmsg, sendmmsg, recvmmsg), the
 * structures are copied into runtime memory once, every pointer in the copy
 * is checked, and `dispatch` runs on the copy; recvmsg's results are written
 * back. Returns 1 with *result set when it handled nr, 0 otherwise. */
typedef int64_t (*lpr_isolation_dispatch_fn)(void *frame, uint64_t nr, uint64_t a0,
    uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int lpr_isolation_dispatch_nested(void *frame, uint64_t nr, const uint64_t args[6],
    lpr_isolation_dispatch_fn dispatch, int64_t *result);
static inline int lpr_isolation_in_window(uint64_t address, uint64_t size)
{
    return address >= LPR_ISOLATION_WINDOW_BASE && address < LPR_ISOLATION_WINDOW_END &&
        size <= LPR_ISOLATION_WINDOW_END - address;
}
#endif

/* Native VM calls for guest-visible memory. In the isolated runtime they
 * never use the window and refuse any range outside the guest range (a hint
 * outside it is dropped, as Linux does for an unusable hint); otherwise they
 * are the plain native calls. */
#if LPR_ISOLATION_ENABLED
int64_t lpr_guest_vm_mmap(uint64_t fd, uint64_t address, uint64_t size,
    uint64_t prot, uint64_t flags, uint64_t offset);
int64_t lpr_guest_vm_munmap(uint64_t address, uint64_t size);
int64_t lpr_guest_vm_mremap(uint64_t address, uint64_t size, uint64_t new_size,
    uint64_t flags, uint64_t target);
#else
#include <pacha/abi.h>
#include <pachaos/abi.h>
int64_t lpr_pacha_syscall2(uint64_t nr, uint64_t a0, uint64_t a1);
int64_t lpr_pacha_syscall5(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4);
int64_t lpr_pacha_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5);
static inline int64_t lpr_guest_vm_mmap(uint64_t fd, uint64_t address, uint64_t size,
    uint64_t prot, uint64_t flags, uint64_t offset)
{
    return lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, fd, address, size, prot, flags, offset);
}
static inline int64_t lpr_guest_vm_munmap(uint64_t address, uint64_t size)
{
    return lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, address, size);
}
static inline int64_t lpr_guest_vm_mremap(uint64_t address, uint64_t size,
    uint64_t new_size, uint64_t flags, uint64_t target)
{
    return lpr_pacha_syscall5(PACHA_VM_SYSCALL_MREMAP, address, size, new_size, flags, target);
}
#endif
#endif /* __ASSEMBLER__ */
#endif
