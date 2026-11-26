#pragma once

#include <stddef.h>
#include <stdint.h>

#include "lpr_image_abi.h"

enum {
    LPR_MANIFEST_FLAG_DEFAULT_STDIO = 1ull << 0,
    LPR_MANIFEST_FLAG_SUPERVISOR = 1ull << 1,
    /* Open the configured default stdio terminal without making it the
     * initial process's controlling terminal.  Session managers such as
     * init can then give the inherited terminal to a child after setsid(),
     * using the normal TIOCSCTTY contract. */
    LPR_MANIFEST_FLAG_STDIO_NOCTTY = 1ull << 2,

    LPR_MANIFEST_ENTRY_OPEN = 1u,

    LPR_MANIFEST_CAPABILITY_CWD_LEASE = 1u << 0,

    LPR_MANIFEST_CTTY_BYTES = 64u,

    /* Linux seccomp modes (SECCOMP_MODE_*), for seccomp_mode. */
    LPR_MANIFEST_SECCOMP_DISABLED = 0u,
    LPR_MANIFEST_SECCOMP_STRICT = 1u,
    LPR_MANIFEST_SECCOMP_FILTER = 2u,
    LPR_MANIFEST_SECCOMP_FILTER_LOG = 1u << 0,
    /* Linux BPF_MAXINSNS, and MAX_INSNS_PER_PATH for a whole chain counting
     * LPR_MANIFEST_SECCOMP_PENALTY instructions per filter. */
    LPR_MANIFEST_SECCOMP_MAX_INSNS = 4096u,
    LPR_MANIFEST_SECCOMP_MAX_PATH = 32768u,
    LPR_MANIFEST_SECCOMP_PENALTY = 4u,
};

#define LPR_MANIFEST_MAGIC 0x3154464e4d52504cull

typedef struct lpr_manifest_entry {
    uint32_t fd;
    uint32_t ofd_index;
    uint32_t ofd_generation;
    uint16_t fd_flags;
    uint16_t state;
    uint64_t effective_rights;
    uint64_t reserved0;
} lpr_manifest_entry_t;

typedef struct lpr_manifest_ofd {
    uint64_t generation;
    uint32_t backend_id;
    uint16_t access_mode;
    uint16_t capability_count;
    uint32_t status_flags;
    uint32_t rights_ceiling;
    uint64_t offset;
    uint64_t record_offset;
    uint32_t record_bytes;
    uint32_t capability_first;
    uint64_t reserved0;
    uint64_t reserved1;
} lpr_manifest_ofd_t;

typedef struct lpr_manifest_capability {
    uint32_t ordinal;
    uint32_t flags;
    uint64_t native_fd;
    uint64_t rights;
} lpr_manifest_capability_t;

/* One seccomp filter of the exec'ing thread, followed by insn_count
 * struct sock_filter instructions (8 bytes each). The section holds the
 * chain oldest first; the new image verifies every program again. */
typedef struct lpr_manifest_seccomp_filter {
    uint32_t insn_count;
    uint32_t flags;
} lpr_manifest_seccomp_filter_t;

typedef struct lpr_manifest {
    uint64_t magic;
    uint64_t byte_size;
    uint64_t transaction_id;
    uint64_t generation;
    uint64_t checksum;
    uint64_t flags;
    uint64_t entry_offset;
    uint64_t entry_count;
    uint64_t ofd_offset;
    uint64_t ofd_count;
    uint64_t capability_offset;
    uint64_t capability_count;
    uint64_t record_offset;
    uint64_t record_bytes;
    uint64_t seccomp_offset;
    uint64_t seccomp_filter_count;
    uint64_t seccomp_bytes;
    uint64_t linux_pid;
    uint64_t linux_ppid;
    uint64_t linux_sid;
    uint64_t linux_pgrp;
    uint64_t linux_next_pid;
    /* Admission state survives exec; inherited entries may exceed soft. */
    uint64_t nofile_soft;
    uint64_t nofile_hard;
    /* exec releases locks, but Linux preserves the locked-memory budget. */
    uint64_t memlock_soft;
    uint64_t memlock_hard;
    uint64_t signal_mask;
    uint64_t signal_ignored_mask;
    /* Linux keeps the calling thread's mode and filters across execve. */
    uint64_t seccomp_mode;
    uint64_t cwd_handle;
    uint64_t cwd_capability_index;
    uint64_t supervisor_token;
    /* One-shot activation channel, not the administrative endpoint or the
     * running image's authenticated control channel. */
    uint64_t supervisor_bootstrap_fd;
    uint64_t owner_generation;
    char ctty[LPR_MANIFEST_CTTY_BYTES];
} lpr_manifest_t;

typedef struct lpr_manifest_layout {
    uint64_t byte_size;
    uint64_t entry_offset;
    uint64_t ofd_offset;
    uint64_t capability_offset;
    uint64_t record_offset;
    uint64_t seccomp_offset;
} lpr_manifest_layout_t;

/* Sections in this order: entries, OFDs, capabilities, backend records, and
 * the 8-byte aligned seccomp filters (seccomp_bytes in all). */
int lpr_manifest_layout(
    uint64_t entry_count,
    uint64_t ofd_count,
    uint64_t capability_count,
    uint64_t record_bytes,
    uint64_t seccomp_bytes,
    lpr_manifest_layout_t *out);
int lpr_manifest_begin(
    void *memory,
    uint64_t capacity,
    const lpr_manifest_layout_t *layout,
    uint64_t entry_count,
    uint64_t ofd_count,
    uint64_t capability_count,
    uint64_t record_bytes,
    uint64_t seccomp_filter_count,
    uint64_t seccomp_bytes);
uint64_t lpr_manifest_checksum(const void *memory, uint64_t byte_size);
int lpr_manifest_seal(lpr_manifest_t *manifest, uint64_t capacity);
int lpr_manifest_validate(const void *memory, uint64_t capacity);

static inline lpr_manifest_entry_t *lpr_manifest_entries(lpr_manifest_t *manifest)
{
    return (lpr_manifest_entry_t *)((uint8_t *)manifest + manifest->entry_offset);
}

static inline lpr_manifest_ofd_t *lpr_manifest_ofds(lpr_manifest_t *manifest)
{
    return (lpr_manifest_ofd_t *)((uint8_t *)manifest + manifest->ofd_offset);
}

static inline lpr_manifest_capability_t *lpr_manifest_capabilities(lpr_manifest_t *manifest)
{
    return (lpr_manifest_capability_t *)((uint8_t *)manifest + manifest->capability_offset);
}

static inline uint8_t *lpr_manifest_seccomp(lpr_manifest_t *manifest)
{
    return (uint8_t *)manifest + manifest->seccomp_offset;
}

_Static_assert(sizeof(lpr_manifest_entry_t) == 32, "lpr manifest entry size");
_Static_assert(sizeof(lpr_manifest_ofd_t) == 64, "lpr manifest ofd size");
_Static_assert(sizeof(lpr_manifest_capability_t) == 24, "lpr manifest capability size");
_Static_assert(sizeof(lpr_manifest_seccomp_filter_t) == 8, "lpr manifest seccomp filter size");
_Static_assert(sizeof(lpr_manifest_t) == 336, "lpr manifest header size");
