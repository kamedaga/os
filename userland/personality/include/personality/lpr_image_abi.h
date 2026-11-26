#pragma once

/* Constants only, so the runtime's assembly includes it as well. */
#ifndef __ASSEMBLER__
#include "personality_abi.h"
#endif

/*
 * Process-image contract shared by filed's Linux exec builder and the LPR
 * runtime.  Keep this header limited to constants: runtime types and helpers
 * belong to their respective internal headers.
 */

/* Fixed process-image mappings. */
#ifdef __ASSEMBLER__
#define LPR_IMAGE_PAGE_SIZE 4096
#else
#define LPR_IMAGE_PAGE_SIZE PERSONALITY_PAGE_SIZE
_Static_assert(PERSONALITY_PAGE_SIZE == 4096, "assembly page size");
#endif
/* Runtime variants live at LPR_IMAGE_RUNTIME_DIR "<variant>" LPR_IMAGE_RUNTIME_SUFFIX.
 * An exec request names one explicitly or inherits the requester's; otherwise
 * LPR_IMAGE_RUNTIME_CONFIG_PATH holds the name, and without it
 * LPR_IMAGE_RUNTIME_DEFAULT_VARIANT is used. */
#define LPR_IMAGE_RUNTIME_DIR "/lib/pacha/lpr/"
#define LPR_IMAGE_RUNTIME_SUFFIX ".so"
#define LPR_IMAGE_RUNTIME_CONFIG_PATH "/etc/pacha/lpr.conf"
#define LPR_IMAGE_RUNTIME_DEFAULT_VARIANT "default"
#define LPR_IMAGE_NOTE_SECTION ".lpr_note"
#define LPR_IMAGE_RUNTIME_BASE_VA 0x04000000ull
#define LPR_IMAGE_MAIN_DYN_BASE_VA 0x10000000ull
#define LPR_IMAGE_INTERP_DYN_BASE_VA 0x20000000ull
#define LPR_LINUX_ET_EXEC_BASE_VA 0x00400000ull

/*
 * Isolated runtime (a note with PERSONALITY_LPR_NOTE_FLAG_ISOLATED; see
 * userland/personality/linux/runtime/ISOLATION.md). filed loads such a
 * runtime at LPR_ISOLATION_WINDOW_BASE with the note's pkey on every
 * segment; the runtime reserves the guard, the rest of the window and the
 * tail before the first guest instruction, so guest memory is exactly
 * [LPR_LOW_USER_MIN_VA, LPR_ISOLATION_GUEST_END). The 4 GiB guard lets a
 * pointer check ignore any length up to its size: a linear access from a
 * guest address faults in the guard before reaching the window.
 */
#define LPR_ISOLATION_PKEY 1u
#define LPR_ISOLATION_TRUSTED_PKRU 0u
#define LPR_ISOLATION_GUEST_PKRU (3u << (2u * LPR_ISOLATION_PKEY))
#define LPR_ISOLATION_USER_TOP_VA 0x0000800000000000ull
#define LPR_ISOLATION_WINDOW_BASE 0x00007e0000000000ull
#define LPR_ISOLATION_WINDOW_SIZE 0x0000010000000000ull
#define LPR_ISOLATION_WINDOW_END (LPR_ISOLATION_WINDOW_BASE + LPR_ISOLATION_WINDOW_SIZE)
#define LPR_ISOLATION_GUARD_SIZE 0x0000000100000000ull
#define LPR_ISOLATION_GUEST_END (LPR_ISOLATION_WINDOW_BASE - LPR_ISOLATION_GUARD_SIZE)
/* The lowest address the kernel maps (its user_low_va). The low guard
 * [this, LPR_LOW_USER_MIN_VA) is reserved too: the kernel's placement wraps
 * around to it once the guest range above is fragmented. */
#define LPR_ISOLATION_LOW_RESERVE_VA 0x00010000ull

/*
 * Initial-entry protocol: AT_ENTRY always names the main executable entry,
 * AT_BASE is zero without PT_INTERP and otherwise names the interpreter base,
 * and the initial instruction pointer is the interpreter entry when present.
 */
#define LPR_IMAGE_INITIAL_STACK_ALIGNMENT 16ull
#define LPR_IMAGE_INITIAL_RANDOM_BYTES 16ull
#define LPR_IMAGE_INITIAL_THREAD_ARG0 0ull
#define LPR_IMAGE_INITIAL_THREAD_ARG1 0ull
#define LPR_IMAGE_SYSCALL_ENTRY_SYMBOL "lpr_syscall_entry"

/* Linux/Pacha auxv keys emitted by the exec builder. */
#define LPR_IMAGE_AT_NULL 0ull
#define LPR_IMAGE_AT_PHDR 3ull
#define LPR_IMAGE_AT_PHENT 4ull
#define LPR_IMAGE_AT_PHNUM 5ull
#define LPR_IMAGE_AT_PAGESZ 6ull
#define LPR_IMAGE_AT_BASE 7ull
#define LPR_IMAGE_AT_ENTRY 9ull
#define LPR_IMAGE_AT_UID 11ull
#define LPR_IMAGE_AT_EUID 12ull
#define LPR_IMAGE_AT_GID 13ull
#define LPR_IMAGE_AT_EGID 14ull
#define LPR_IMAGE_AT_HWCAP 16ull
#define LPR_IMAGE_AT_CLKTCK 17ull
#define LPR_IMAGE_AT_SECURE 23ull
#define LPR_IMAGE_AT_RANDOM 25ull
#define LPR_IMAGE_AT_EXECFN 31ull
#define LPR_IMAGE_AT_BOOTSTRAP_FD 0x70000000ull

/* Low zpoline mapping and guard hole. */
#define LPR_ZPOLINE_PAGE_VA 0ull
#define LPR_ZPOLINE_PAGE_SIZE LPR_IMAGE_PAGE_SIZE
#define LPR_LOW_GUARD_START_VA (LPR_ZPOLINE_PAGE_VA + LPR_ZPOLINE_PAGE_SIZE)
#define LPR_LOW_GUARD_END_VA 0x00100000ull
#define LPR_LOW_GUARD_SIZE (LPR_LOW_GUARD_END_VA - LPR_LOW_GUARD_START_VA)
#define LPR_LOW_USER_MIN_VA LPR_LOW_GUARD_END_VA

/* Patched Linux syscall instruction and the direct-call NOP sled. */
#define LPR_ZPOLINE_PATCH_FROM0 0x0fu
#define LPR_ZPOLINE_PATCH_FROM1 0x05u
#define LPR_ZPOLINE_PATCH_TO0 0xffu
#define LPR_ZPOLINE_PATCH_TO1 0xd0u
#define LPR_ZPOLINE_NOP_BYTE 0x90u
#define LPR_ZPOLINE_SHIM_OFFSET 512u
#define LPR_ZPOLINE_SHIM_SIZE 14u
#define LPR_ZPOLINE_DIRECT_LIMIT LPR_ZPOLINE_SHIM_OFFSET
#define LPR_ZPOLINE_MAX_SYSCALL_NR LPR_ZPOLINE_DIRECT_LIMIT

/* Common zpoline shim: pop %rcx; movabs handler,%r11; jmp *%r11. */
#define LPR_ZPOLINE_SHIM_POP_RCX_OFFSET 0u
#define LPR_ZPOLINE_SHIM_POP_RCX_BYTE 0x59u
#define LPR_ZPOLINE_SHIM_MOVABS_R11_OFFSET 1u
#define LPR_ZPOLINE_SHIM_MOVABS_R11_BYTE0 0x49u
#define LPR_ZPOLINE_SHIM_MOVABS_R11_BYTE1 0xbbu
#define LPR_ZPOLINE_SHIM_HANDLER_VA_OFFSET 3u
#define LPR_ZPOLINE_SHIM_HANDLER_VA_SIZE 8u
#define LPR_ZPOLINE_SHIM_JMP_R11_OFFSET 11u
#define LPR_ZPOLINE_SHIM_JMP_R11_BYTE0 0x41u
#define LPR_ZPOLINE_SHIM_JMP_R11_BYTE1 0xffu
#define LPR_ZPOLINE_SHIM_JMP_R11_BYTE2 0xe3u

/* Bootstrap VMO and fixed descriptor inherited by the new process. */
#define LPR_GPUD_DRM_ENDPOINT_FD 243
#define LPR_INPUTD_INPUT_ENDPOINT_FD 244
#define LPR_BOOTSTRAP_FD 245
#define LPR_SUPERVISOR_ENDPOINT_FD 246
#define LPR_INSTALL_DISK_ENDPOINT_FD 247
#define LPR_INSTALL_MEDIA_ENDPOINT_FD 248
#define LPR_INSTALL_ROOT_ENDPOINT_FD 249
