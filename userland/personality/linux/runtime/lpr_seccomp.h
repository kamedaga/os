#pragma once
/* Linux seccomp(2) for the isolated runtime (ISOLATION.md "seccomp").
 *
 * Every guest syscall is evaluated before the runtime acts on it: before the
 * pkey_mprotect rewrite, lpr_isolation_admit, nested copies and the handler.
 * Mode and filter chain are per thread, as in Linux, and live in the
 * thread's signal slot (runtime memory, the runtime's key). A filter is an
 * immutable, read-only private mapping once published; it is reached only
 * through a thread's chain or another filter's prev, and freed with its last
 * reference. The unisolated runtime has no write boundary between guest and
 * runtime, so it offers no seccomp at all (as a kernel without
 * CONFIG_SECCOMP): seccomp(2) is ENOSYS there and these entry points are not
 * built. */
#include <stdint.h>
#include "lpr_seccomp_bpf.h"

struct lpr_linux_user_frame;
struct lpr_signal_thread_state;

#define LPR_SECCOMP_MODE_DISABLED 0u
#define LPR_SECCOMP_MODE_STRICT 1u
#define LPR_SECCOMP_MODE_FILTER 2u

struct lpr_seccomp_filter {
    const struct lpr_seccomp_filter *prev;
    uint64_t map_bytes;
    uint32_t refs;
    uint32_t len;
    /* SECCOMP_FILTER_FLAG_LOG */
    uint32_t log;
    /* Filters in the chain ending here, this one included. */
    uint32_t depth;
    /* Instructions in that chain; MAX_INSNS_PER_PATH adds the per-filter
     * penalty (lpr_seccomp_chain_fits). */
    uint32_t path_insns;
    uint32_t reserved0;
    /* Read-only pages after this header page. */
    const struct lpr_seccomp_insn *prog;
};

/* The creator's mode and chain, held for a new thread from clone() until the
 * thread adopts them, before it runs any guest code. */
struct lpr_seccomp_pending {
    struct lpr_seccomp_pending *next;
    uint32_t mode;
    uint32_t reserved0;
    const struct lpr_seccomp_filter *filter;
};

/* The guest syscall NR with ARGS, issued at IP (the address after the
 * SYSCALL, Linux's instruction_pointer). Returns 0 when the runtime may run
 * it, 1 when seccomp decided it and *RESULT is the syscall's return value.
 * TRAP and the kill actions do not return. FRAME is the guest's syscall
 * frame; without one (host tests) a TRAP ends the process like a kill. */
int lpr_seccomp_enter(struct lpr_linux_user_frame *frame, uint64_t nr,
    const uint64_t args[6], int64_t *result);

/* The legacy vsyscall getcpu at 0xffffffffff600800, from its fault frame:
 * evaluated as Linux does, nr getcpu and IP the vsyscall address. Returns 0
 * to emulate the call, 1 with *RESULT when it is skipped (the caller emulates
 * the return), and 2 when the action is TRAP: the caller delivers SIGSYS with
 * *DATA. The kill actions do not return. */
int lpr_seccomp_vsyscall(const uint64_t args[6], int64_t *result,
    uint32_t *data);

int64_t lpr_seccomp_syscall(uint64_t op, uint64_t flags, uint64_t uargs);
int64_t lpr_seccomp_prctl_set(uint64_t mode, uint64_t filter);
int64_t lpr_seccomp_prctl_get(void);

/* Thread lifecycle. begin, in the creator, before the new thread can run;
 * abort when it never will; adopt, in the new thread, before guest code;
 * exiting, when the calling thread starts to exit (TSYNC skips it from then
 * on, as Linux skips PF_EXITING); retire, for an exiting thread's slot:
 * drops the chain, zeroes STATE and stores 0 to the slot's TID word. */
void lpr_seccomp_clone_begin(struct lpr_seccomp_pending *pending);
void lpr_seccomp_clone_abort(struct lpr_seccomp_pending *pending);
void lpr_seccomp_clone_adopt(struct lpr_seccomp_pending *pending);
void lpr_seccomp_thread_exiting(void);
/* Around the native fork's memory copy, and first in the forked child, with
 * the surviving thread's state (still the copy at its original slot). */
void lpr_seccomp_fork_lock(void);
void lpr_seccomp_fork_unlock(void);
void lpr_seccomp_after_fork_child(struct lpr_signal_thread_state *self);
void lpr_seccomp_thread_retire(struct lpr_signal_thread_state *state,
    volatile uint32_t *tid);

/* execve keeps the calling thread's mode and chain. hold snapshots them
 * (with a reference) and makes TSYNC wait until release; write puts the
 * chain, oldest first, into a manifest seccomp section of BYTES; release
 * ends the hold when the old image continues. inherit installs a section in
 * the new image's first thread, verifying every program; 0, or -1 when the
 * section is not one an exec can have produced. */
struct lpr_seccomp_exec {
    const struct lpr_seccomp_filter *chain;
    uint64_t bytes;
    uint64_t filter_count;
    uint32_t mode;
    uint32_t held;
};
int lpr_seccomp_exec_hold(struct lpr_seccomp_exec *exec);
void lpr_seccomp_exec_write(const struct lpr_seccomp_exec *exec, uint8_t *section);
void lpr_seccomp_exec_release(struct lpr_seccomp_exec *exec);
int lpr_seccomp_inherit(uint64_t mode, const uint8_t *section, uint64_t filter_count,
    uint64_t bytes);

/* The mode and filter count of this process's thread GUEST_TID, for
 * /proc/<pid>/status (Seccomp, Seccomp_filters); -1 when no such thread. */
int lpr_seccomp_status(uint64_t guest_tid, uint32_t *mode, uint32_t *filters);

/* Fault recovery for the guest reads below (vector 14 at the load). */
uintptr_t lpr_seccomp_copy_fault_target(uint64_t vector, uint64_t error,
    uint64_t rip);
