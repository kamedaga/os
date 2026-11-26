#include "lpr_seccomp.h"
#include "lpr_filed_internal.h"
#include "lpr_fault_diag.h"
#include "lpr_isolation.h"
#include "lpr_linux_syscall.h"
#include <personality/lpr_manifest.h>

#if LPR_ISOLATION_ENABLED

/* Linux UAPI (include/uapi/linux/seccomp.h). */
enum {
    SET_MODE_STRICT = 0,
    SET_MODE_FILTER = 1,
    GET_ACTION_AVAIL = 2,
    GET_NOTIF_SIZES = 3,
};
enum {
    FLAG_TSYNC = 1u << 0,
    FLAG_LOG = 1u << 1,
    FLAG_SPEC_ALLOW = 1u << 2,
    FLAG_TSYNC_ESRCH = 1u << 4,
};
enum { SIGSYS = 31, MAX_ERRNO = 4095 };
enum { NR_READ = 0, NR_WRITE = 1, NR_RT_SIGRETURN = 15, NR_EXIT = 60,
    NR_GETCPU = 309, NR_URETPROBE = 335, NR_UPROBE = 336 };
#define VSYSCALL_GETCPU UINT64_C(0xffffffffff600800)

extern int64_t lpr_seccomp_copy_in(void *dst, uint64_t src, uint64_t bytes);
extern unsigned char lpr_seccomp_copy_load[], lpr_seccomp_copy_bad[];

/* Serializes every change of any thread's mode or chain: installs, TSYNC,
 * a new thread adopting its creator's chain, and exit. A leaf lock: nothing
 * else is taken under it. A thread reads its own chain without it. */
static volatile uint32_t seccomp_lock;
/* Threads created but not yet running guest code (lpr_seccomp_clone_*).
 * TSYNC updates these as well, as Linux does for a new task it already
 * linked into the thread group. */
static struct lpr_seccomp_pending *pending_head;
/* Monotonic for this process image: set before any thread's mode becomes
 * nonzero. While it is clear no thread can be filtered, so entry need not
 * find the calling thread's slot. A thread that installs sees its own store;
 * a TSYNC racing another thread's syscall orders that syscall before it. */
static uint32_t seccomp_used;
/* Execs between their snapshot of the caller's chain and the end of the old
 * image. A TSYNC waits them out, as Linux's TSYNC waits on
 * cred_guard_mutex: it cannot change a chain an exec has already copied. */
static volatile uint32_t exec_holds;

static void mark_used(void)
{
    __atomic_store_n(&seccomp_used, 1u, __ATOMIC_RELEASE);
}

uintptr_t lpr_seccomp_copy_fault_target(uint64_t vector, uint64_t error, uint64_t rip)
{
    /* A guest read the runtime makes for seccomp(2): read, not fetch. */
    return vector == 14 && !(error & 2) && !(error & 16) &&
        rip == (uintptr_t)lpr_seccomp_copy_load ? (uintptr_t)lpr_seccomp_copy_bad : 0;
}

/* copy_from_user(): EFAULT for any byte outside mapped guest memory. */
static int copy_in(void *dst, uint64_t src, uint64_t bytes)
{
    if (!lpr_guest_range_ok(src, bytes) || (bytes && !src)) return -LPR_LINUX_EFAULT;
    return lpr_seccomp_copy_in(dst, src, bytes) ? -LPR_LINUX_EFAULT : 0;
}

static void filter_get(const struct lpr_seccomp_filter *filter)
{
    if (filter)
        (void)__atomic_add_fetch(&((struct lpr_seccomp_filter *)filter)->refs, 1u,
            __ATOMIC_RELAXED);
}

static void filter_unmap(struct lpr_seccomp_filter *filter)
{
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, (uint64_t)(uintptr_t)filter,
        filter->map_bytes);
}

static void filter_put(const struct lpr_seccomp_filter *filter)
{
    while (filter) {
        struct lpr_seccomp_filter *dead = (struct lpr_seccomp_filter *)filter;
        if (__atomic_sub_fetch(&dead->refs, 1u, __ATOMIC_ACQ_REL)) return;
        filter = dead->prev;
        filter_unmap(dead);
    }
}

static int is_ancestor(const struct lpr_seccomp_filter *parent,
    const struct lpr_seccomp_filter *child)
{
    if (!parent) return 1;
    for (; child; child = child->prev)
        if (child == parent) return 1;
    return 0;
}

/* seccomp_log() with Linux's default actions_logged: every action but
 * ALLOW, the non-fatal ones only when the filter asked (FLAG_LOG). */
static void seccomp_log(int32_t nr, uint32_t sig, uint32_t action, int requested,
    uint64_t ip)
{
    int log;
    switch (action) {
    case LPR_SECCOMP_RET_ALLOW: log = 0; break;
    case LPR_SECCOMP_RET_TRAP:
    case LPR_SECCOMP_RET_ERRNO:
    case LPR_SECCOMP_RET_TRACE:
    case LPR_SECCOMP_RET_USER_NOTIF: log = requested; break;
    default: log = 1; break;
    }
    if (!log) return;
    char text[192];
    struct lpr_fault_line line = { text, 0, sizeof(text) };
    lpr_fault_literal(&line, "[lpr] seccomp pid=");
    lpr_fault_number(&line, (uint64_t)(uint32_t)lpr_linux_current_pid, 10);
    lpr_fault_literal(&line, " tid=");
    lpr_fault_number(&line, (uint64_t)lpr_linux_guest_tid(), 10);
    lpr_fault_literal(&line, " sig=");
    lpr_fault_number(&line, sig, 10);
    lpr_fault_literal(&line, " arch=c000003e syscall=");
    lpr_fault_number(&line, (uint64_t)(uint32_t)nr, 10);
    lpr_fault_literal(&line, " ip=0x");
    lpr_fault_number(&line, ip, 16);
    lpr_fault_literal(&line, " code=0x");
    lpr_fault_number(&line, action, 16);
    lpr_fault_literal(&line, "\n");
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_LOG, (uint64_t)(uintptr_t)text, line.length);
}

/* seccomp_run_filters(): every filter, newest first. */
static uint32_t run_chain(const struct lpr_seccomp_filter *filter,
    const struct lpr_seccomp_data *data, const struct lpr_seccomp_filter **match)
{
    uint32_t kept = LPR_SECCOMP_RET_ALLOW;
    *match = 0;
    for (; filter; filter = filter->prev) {
        const uint32_t next = lpr_seccomp_select(kept,
            lpr_seccomp_bpf_run(filter->prog, filter->len, data));
        if (next != kept) {
            kept = next;
            *match = filter;
        }
    }
    return kept;
}

enum { PROCEED, SKIP, TRAP };

/* __secure_computing() for one syscall of the calling thread. */
static int decide(const struct lpr_linux_user_frame *frame, uint64_t nr_raw,
    const uint64_t args[6], uint64_t ip, int64_t *result, uint32_t *trap_data)
{
    /* An exec'd image restores the chain it inherited from the manifest
     * before it decides its first syscall (lpr_load_manifest). */
    if (!lpr_manifest_checked) (void)lpr_load_manifest();
    if (!__atomic_load_n(&seccomp_used, __ATOMIC_ACQUIRE)) return PROCEED;
    lpr_signal_thread_state_t *state = frame && frame->runtime_signal_state ?
        (lpr_signal_thread_state_t *)(uintptr_t)frame->runtime_signal_state :
        lpr_signal_thread_state_current();
    const uint32_t mode = __atomic_load_n(&state->seccomp_mode, __ATOMIC_ACQUIRE);
    if (mode == LPR_SECCOMP_MODE_DISABLED) return PROCEED;
    /* Linux reads the number as an int (do_syscall_64). */
    const int32_t nr = (int32_t)nr_raw;
    /* seccomp_uprobe_exception(): never filtered, in either mode. */
    if (nr == NR_URETPROBE || nr == NR_UPROBE) return PROCEED;
    if (mode == LPR_SECCOMP_MODE_STRICT) {
        if (nr == NR_READ || nr == NR_WRITE || nr == NR_EXIT || nr == NR_RT_SIGRETURN)
            return PROCEED;
        seccomp_log(nr, LPR_LINUX_SIGKILL, LPR_SECCOMP_RET_KILL_THREAD, 1, ip);
        lpr_linux_exit_thread_signaled(LPR_LINUX_SIGKILL);
    }
    struct lpr_seccomp_data data = {
        .nr = nr,
        .arch = LPR_SECCOMP_AUDIT_ARCH_X86_64,
        .instruction_pointer = ip,
    };
    for (unsigned i = 0; i < 6; ++i) data.args[i] = args[i];
    const struct lpr_seccomp_filter *match;
    const uint32_t ret = run_chain(
        __atomic_load_n(&state->seccomp_filter, __ATOMIC_ACQUIRE), &data, &match);
    const uint32_t action = ret & LPR_SECCOMP_RET_ACTION_FULL;
    const uint32_t value = ret & LPR_SECCOMP_RET_DATA;
    const int requested = match && match->log;
    switch (action) {
    case LPR_SECCOMP_RET_ERRNO:
        *result = -(int64_t)(value > MAX_ERRNO ? MAX_ERRNO : value);
        seccomp_log(nr, 0, action, requested, ip);
        return SKIP;
    case LPR_SECCOMP_RET_TRAP:
        seccomp_log(nr, 0, action, requested, ip);
        *trap_data = value;
        return TRAP;
    case LPR_SECCOMP_RET_TRACE:
        /* No tracer can attach (no ptrace): ENOSYS, as Linux without one. */
    case LPR_SECCOMP_RET_USER_NOTIF:
        /* No listener can exist (no NEW_LISTENER): ENOSYS, as Linux. */
        *result = -LPR_LINUX_ENOSYS;
        seccomp_log(nr, 0, action, requested, ip);
        return SKIP;
    case LPR_SECCOMP_RET_LOG:
        seccomp_log(nr, 0, action, 1, ip);
        return PROCEED;
    case LPR_SECCOMP_RET_ALLOW:
        return PROCEED;
    case LPR_SECCOMP_RET_KILL_THREAD:
        seccomp_log(nr, SIGSYS, action, 1, ip);
        lpr_linux_exit_thread_signaled(SIGSYS);
    default:
        /* KILL_PROCESS and every unknown action. */
        seccomp_log(nr, SIGSYS, action, 1, ip);
        lpr_linux_exit_for_signal(SIGSYS);
    }
}

int lpr_seccomp_enter(struct lpr_linux_user_frame *frame, uint64_t nr,
    const uint64_t args[6], int64_t *result)
{
    uint32_t data = 0;
    const uint64_t ip = frame ? frame->rip : 0;
    switch (decide(frame, nr, args, ip, result, &data)) {
    case PROCEED:
        return 0;
    case SKIP:
        return 1;
    default:
        if (!frame) {
            seccomp_log((int32_t)nr, SIGSYS, LPR_SECCOMP_RET_KILL_PROCESS, 1, 0);
            lpr_linux_exit_for_signal(SIGSYS);
        }
        lpr_linux_seccomp_trap_syscall(frame, (int32_t)nr, data);
    }
}

int lpr_seccomp_vsyscall(const uint64_t args[6], int64_t *result, uint32_t *data)
{
    switch (decide(0, NR_GETCPU, args, VSYSCALL_GETCPU, result, data)) {
    case PROCEED: return 0;
    case SKIP: return 1;
    default: return 2;
    }
}

/* seccomp_may_assign_mode() */
static int may_assign(const lpr_signal_thread_state_t *state, uint32_t mode)
{
    return state->seccomp_mode == LPR_SECCOMP_MODE_DISABLED || state->seccomp_mode == mode;
}

static int64_t set_mode_strict(void)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&seccomp_lock);
    const int ok = may_assign(state, LPR_SECCOMP_MODE_STRICT);
    if (ok) mark_used();
    if (ok) __atomic_store_n(&state->seccomp_mode, LPR_SECCOMP_MODE_STRICT, __ATOMIC_RELEASE);
    lpr_state_unlock(&seccomp_lock);
    return ok ? 0 : -LPR_LINUX_EINVAL;
}

/* struct sock_fprog */
struct guest_fprog {
    uint16_t len;
    uint16_t pad[3];
    uint64_t filter;
};
_Static_assert(sizeof(struct guest_fprog) == 16, "sock_fprog layout");

/* A filter with LEN instructions from SRC (guest memory when FROM_GUEST):
 * copied once into a fresh private mapping, and only that copy is verified
 * and later run. The header page stays writable for the reference count;
 * the program pages are read-only once verified. 0, -EFAULT, -EINVAL or
 * -ENOMEM. */
static int64_t build_filter(const uint8_t *src, uint32_t len, int from_guest,
    struct lpr_seccomp_filter **out)
{
    const uint64_t prog_bytes = (uint64_t)len * sizeof(struct lpr_seccomp_insn);
    const uint64_t map_bytes = 4096u + ((prog_bytes + 4095u) & ~UINT64_C(4095));
    const int64_t mapped = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, 0, 0, map_bytes,
        PACHAOS_PROT_READ | PACHAOS_PROT_WRITE, PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
    if (mapped < 4096) return -LPR_LINUX_ENOMEM;
    struct lpr_seccomp_filter *filter = (struct lpr_seccomp_filter *)(uintptr_t)mapped;
    struct lpr_seccomp_insn *prog = (struct lpr_seccomp_insn *)(uintptr_t)(mapped + 4096);
    filter->map_bytes = map_bytes;
    filter->len = len;
    filter->prog = prog;
    if (from_guest) {
        if (copy_in(prog, (uint64_t)(uintptr_t)src, prog_bytes)) {
            filter_unmap(filter);
            return -LPR_LINUX_EFAULT;
        }
    } else {
        lpr_memcpy(prog, src, prog_bytes);
    }
    if (lpr_seccomp_bpf_check(prog, len)) {
        filter_unmap(filter);
        return -LPR_LINUX_EINVAL;
    }
    if (lpr_pacha_syscall3(PACHAOS_SYSCALL_MPROTECT, (uint64_t)(uintptr_t)prog,
            map_bytes - 4096u, PACHAOS_PROT_READ)) {
        filter_unmap(filter);
        return -LPR_LINUX_ENOMEM;
    }
    filter->refs = 1;
    *out = filter;
    return 0;
}

/* seccomp_prepare_user_filter(): one fixed-size copy of the sock_fprog,
 * then the program (build_filter). */
static int64_t prepare(uint64_t uargs, struct lpr_seccomp_filter **out)
{
    struct guest_fprog fprog;
    if (copy_in(&fprog, uargs, sizeof(fprog))) return -LPR_LINUX_EFAULT;
    if (fprog.len == 0 || fprog.len > LPR_SECCOMP_MAX_INSNS) return -LPR_LINUX_EINVAL;
    /* No new privileges is always set for a Linux guest (prctl compat), so
     * the CAP_SYS_ADMIN alternative never decides; EACCES cannot occur. */
    /* bpf_check_basics_ok() */
    if (!fprog.filter) return -LPR_LINUX_EINVAL;
    return build_filter((const uint8_t *)(uintptr_t)fprog.filter, fprog.len, 1, out);
}

struct tsync_scan {
    const lpr_signal_thread_state_t *caller;
    const struct lpr_seccomp_filter *caller_filter;
    const struct lpr_seccomp_filter *install;
    uint32_t blocking_tid;
    int blocked;
};

static int can_sync(uint32_t mode, const struct lpr_seccomp_filter *filter,
    const struct lpr_seccomp_filter *caller_filter)
{
    return mode == LPR_SECCOMP_MODE_DISABLED ||
        (mode == LPR_SECCOMP_MODE_FILTER && is_ancestor(filter, caller_filter));
}

/* seccomp_can_sync_threads(): the first thread that is neither unfiltered
 * nor on an ancestor of the caller's chain. Exiting threads are skipped. */
static void tsync_check(lpr_signal_thread_state_t *state, uint32_t tid, void *raw)
{
    struct tsync_scan *scan = raw;
    if (scan->blocked || state == scan->caller || state->seccomp_exiting) return;
    if (!can_sync(state->seccomp_mode, state->seccomp_filter, scan->caller_filter)) {
        scan->blocked = 1;
        scan->blocking_tid = tid;
    }
}

/* seccomp_sync_threads(). The replaced chain is an ancestor of the new one,
 * so a thread evaluating it concurrently keeps reading live filters. */
static void tsync_apply(lpr_signal_thread_state_t *state, uint32_t tid, void *raw)
{
    (void)tid;
    struct tsync_scan *scan = raw;
    if (state == scan->caller || state->seccomp_exiting) return;
    filter_get(scan->install);
    const struct lpr_seccomp_filter *old = state->seccomp_filter;
    __atomic_store_n(&state->seccomp_filter, scan->install, __ATOMIC_RELEASE);
    __atomic_store_n(&state->seccomp_mode, LPR_SECCOMP_MODE_FILTER, __ATOMIC_RELEASE);
    /* Never the last reference: OLD is still the new chain's ancestor. */
    filter_put(old);
}

static int64_t set_mode_filter(uint32_t flags, uint64_t uargs)
{
    /* SECCOMP_FILTER_FLAG_MASK less NEW_LISTENER and WAIT_KILLABLE_RECV:
     * there is no listener, so those are flags this kernel does not know.
     * SPEC_ALLOW is accepted and changes nothing, as on a Linux kernel whose
     * speculation mitigations are prctl-controlled (the default). */
    if (flags & ~(uint32_t)(FLAG_TSYNC | FLAG_LOG | FLAG_SPEC_ALLOW | FLAG_TSYNC_ESRCH))
        return -LPR_LINUX_EINVAL;
    struct lpr_seccomp_filter *filter = 0;
    const int64_t prepared = prepare(uargs, &filter);
    if (prepared) return prepared;
    if (flags & FLAG_LOG) filter->log = 1;

    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&seccomp_lock);
    while ((flags & FLAG_TSYNC) && exec_holds) {
        const uint32_t holds = exec_holds;
        lpr_state_unlock(&seccomp_lock);
        (void)lpr_pacha_syscall4(PACHAOS_SYSCALL_FUTEX_WAIT,
            (uint64_t)(uintptr_t)&exec_holds, holds, 0, PACHA_WAIT_UNINTERRUPTIBLE);
        lpr_state_lock(&seccomp_lock);
    }
    int64_t status = 0;
    const struct lpr_seccomp_filter *current = state->seccomp_filter;
    if (!may_assign(state, LPR_SECCOMP_MODE_FILTER)) {
        status = -LPR_LINUX_EINVAL;
    } else if (!lpr_seccomp_chain_fits(filter->len, current ? current->path_insns : 0,
                   current ? current->depth : 0)) {
        /* seccomp_attach_filter(): MAX_INSNS_PER_PATH */
        status = -LPR_LINUX_ENOMEM;
    } else if (flags & FLAG_TSYNC) {
        struct tsync_scan scan = { .caller = state, .caller_filter = current };
        lpr_signal_thread_for_each(tsync_check, &scan);
        for (struct lpr_seccomp_pending *p = pending_head; p && !scan.blocked; p = p->next)
            if (!can_sync(p->mode, p->filter, current)) {
                scan.blocked = 1;
                scan.blocking_tid = 0;
            }
        if (scan.blocked) {
            /* A not yet started thread has no TID the caller could name. */
            status = (flags & FLAG_TSYNC_ESRCH) || !scan.blocking_tid ? -LPR_LINUX_ESRCH :
                lpr_linux_guest_tid_of(scan.blocking_tid);
        }
    }
    if (status == 0) {
        filter->prev = current;
        filter->depth = (current ? current->depth : 0) + 1u;
        filter->path_insns = (current ? current->path_insns : 0) + filter->len;
        mark_used();
        /* The caller's reference to CURRENT becomes FILTER's prev. */
        __atomic_store_n(&state->seccomp_filter, filter, __ATOMIC_RELEASE);
        __atomic_store_n(&state->seccomp_mode, LPR_SECCOMP_MODE_FILTER, __ATOMIC_RELEASE);
        if (flags & FLAG_TSYNC) {
            struct tsync_scan scan = { .caller = state, .install = filter };
            lpr_signal_thread_for_each(tsync_apply, &scan);
            for (struct lpr_seccomp_pending *p = pending_head; p; p = p->next) {
                filter_get(filter);
                const struct lpr_seccomp_filter *old = p->filter;
                p->filter = filter;
                p->mode = LPR_SECCOMP_MODE_FILTER;
                filter_put(old);
            }
        }
    }
    lpr_state_unlock(&seccomp_lock);
    if (status != 0) filter_put(filter);
    return status;
}

/* seccomp_get_action_avail() */
static int64_t get_action_avail(uint64_t uargs)
{
    uint32_t action;
    if (copy_in(&action, uargs, sizeof(action))) return -LPR_LINUX_EFAULT;
    switch (action) {
    case LPR_SECCOMP_RET_KILL_PROCESS:
    case LPR_SECCOMP_RET_KILL_THREAD:
    case LPR_SECCOMP_RET_TRAP:
    case LPR_SECCOMP_RET_ERRNO:
    case LPR_SECCOMP_RET_TRACE:
    case LPR_SECCOMP_RET_LOG:
    case LPR_SECCOMP_RET_ALLOW:
        return 0;
    default:
        /* USER_NOTIF needs a listener, which cannot be created. */
        return -LPR_LINUX_EOPNOTSUPP;
    }
}

/* do_seccomp(). The guest pointer is checked where it is read, after the
 * operation and flag checks Linux makes first (it is not in the admit
 * table, which would answer EFAULT before them). */
int64_t lpr_seccomp_syscall(uint64_t op_raw, uint64_t flags_raw, uint64_t uargs)
{
    /* Both are unsigned int in the Linux prototype. */
    const uint32_t op = (uint32_t)op_raw, flags = (uint32_t)flags_raw;
    switch (op) {
    case SET_MODE_STRICT:
        if (flags || uargs) return -LPR_LINUX_EINVAL;
        return set_mode_strict();
    case SET_MODE_FILTER:
        return set_mode_filter(flags, uargs);
    case GET_ACTION_AVAIL:
        if (flags) return -LPR_LINUX_EINVAL;
        return get_action_avail(uargs);
    case GET_NOTIF_SIZES:
        /* There are no notifications: the operation does not exist. */
    default:
        return -LPR_LINUX_EINVAL;
    }
}

/* prctl_set_seccomp(): strict ignores the filter argument, no flags. */
int64_t lpr_seccomp_prctl_set(uint64_t mode, uint64_t filter)
{
    if (mode == LPR_SECCOMP_MODE_STRICT) return lpr_seccomp_syscall(SET_MODE_STRICT, 0, 0);
    if (mode == LPR_SECCOMP_MODE_FILTER) return lpr_seccomp_syscall(SET_MODE_FILTER, 0, filter);
    return -LPR_LINUX_EINVAL;
}

int64_t lpr_seccomp_prctl_get(void)
{
    return __atomic_load_n(&lpr_signal_thread_state_current()->seccomp_mode, __ATOMIC_ACQUIRE);
}

void lpr_seccomp_clone_begin(struct lpr_seccomp_pending *pending)
{
    const lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&seccomp_lock);
    pending->mode = state->seccomp_mode;
    pending->filter = state->seccomp_filter;
    filter_get(pending->filter);
    pending->next = pending_head;
    pending_head = pending;
    lpr_state_unlock(&seccomp_lock);
}

static void pending_unlink_locked(struct lpr_seccomp_pending *pending)
{
    for (struct lpr_seccomp_pending **at = &pending_head; *at; at = &(*at)->next)
        if (*at == pending) {
            *at = pending->next;
            return;
        }
}

void lpr_seccomp_clone_abort(struct lpr_seccomp_pending *pending)
{
    lpr_state_lock(&seccomp_lock);
    pending_unlink_locked(pending);
    const struct lpr_seccomp_filter *filter = pending->filter;
    pending->filter = 0;
    lpr_state_unlock(&seccomp_lock);
    filter_put(filter);
}

void lpr_seccomp_clone_adopt(struct lpr_seccomp_pending *pending)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&seccomp_lock);
    pending_unlink_locked(pending);
    /* A TSYNC may have reached this slot already; PENDING has seen the same
     * TSYNC, so it is the state to keep. */
    const struct lpr_seccomp_filter *old = state->seccomp_filter;
    __atomic_store_n(&state->seccomp_filter, pending->filter, __ATOMIC_RELEASE);
    __atomic_store_n(&state->seccomp_mode, pending->mode, __ATOMIC_RELEASE);
    pending->filter = 0;
    lpr_state_unlock(&seccomp_lock);
    filter_put(old);
}

int lpr_seccomp_exec_hold(struct lpr_seccomp_exec *exec)
{
    const lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&seccomp_lock);
    ++exec_holds;
    exec->mode = state->seccomp_mode;
    exec->chain = state->seccomp_filter;
    filter_get(exec->chain);
    lpr_state_unlock(&seccomp_lock);
    exec->held = 1;
    exec->filter_count = 0;
    exec->bytes = 0;
    for (const struct lpr_seccomp_filter *f = exec->chain; f; f = f->prev) {
        ++exec->filter_count;
        exec->bytes += sizeof(lpr_manifest_seccomp_filter_t) +
            (uint64_t)f->len * sizeof(struct lpr_seccomp_insn);
    }
    return 0;
}

void lpr_seccomp_exec_write(const struct lpr_seccomp_exec *exec, uint8_t *section)
{
    /* Oldest first: write each filter at its offset from the end. */
    uint64_t end = exec->bytes;
    for (const struct lpr_seccomp_filter *f = exec->chain; f; f = f->prev) {
        const uint64_t prog_bytes = (uint64_t)f->len * sizeof(struct lpr_seccomp_insn);
        end -= sizeof(lpr_manifest_seccomp_filter_t) + prog_bytes;
        lpr_manifest_seccomp_filter_t *record = (lpr_manifest_seccomp_filter_t *)(section + end);
        record->insn_count = f->len;
        record->flags = f->log ? LPR_MANIFEST_SECCOMP_FILTER_LOG : 0u;
        lpr_memcpy(record + 1, f->prog, prog_bytes);
    }
}

void lpr_seccomp_exec_release(struct lpr_seccomp_exec *exec)
{
    if (!exec->held) return;
    exec->held = 0;
    lpr_state_lock(&seccomp_lock);
    --exec_holds;
    lpr_state_unlock(&seccomp_lock);
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_FUTEX_WAKE,
        (uint64_t)(uintptr_t)&exec_holds, UINT32_MAX);
    filter_put(exec->chain);
    exec->chain = 0;
}

int lpr_seccomp_inherit(uint64_t mode, const uint8_t *section, uint64_t filter_count,
    uint64_t bytes)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    if (mode == LPR_SECCOMP_MODE_DISABLED) return filter_count || bytes ? -1 : 0;
    if (mode == LPR_SECCOMP_MODE_STRICT) {
        if (filter_count || bytes) return -1;
        mark_used();
        __atomic_store_n(&state->seccomp_mode, LPR_SECCOMP_MODE_STRICT, __ATOMIC_RELEASE);
        return 0;
    }
    if (mode != LPR_SECCOMP_MODE_FILTER || !filter_count) return -1;
    /* lpr_manifest_validate() checked the structure; every program is
     * verified again here, exactly as an install verifies it. */
    const struct lpr_seccomp_filter *chain = 0;
    uint64_t offset = 0;
    for (uint64_t i = 0; i < filter_count; ++i) {
        if (bytes - offset < sizeof(lpr_manifest_seccomp_filter_t)) goto fail;
        const lpr_manifest_seccomp_filter_t *record =
            (const lpr_manifest_seccomp_filter_t *)(section + offset);
        const uint32_t len = record->insn_count;
        const uint64_t prog_bytes = (uint64_t)len * sizeof(struct lpr_seccomp_insn);
        if (!len || len > LPR_SECCOMP_MAX_INSNS ||
            bytes - offset - sizeof(*record) < prog_bytes ||
            (record->flags & ~(uint32_t)LPR_MANIFEST_SECCOMP_FILTER_LOG) ||
            !lpr_seccomp_chain_fits(len, chain ? chain->path_insns : 0,
                chain ? chain->depth : 0))
            goto fail;
        struct lpr_seccomp_filter *filter = 0;
        if (build_filter((const uint8_t *)(record + 1), len, 0, &filter)) goto fail;
        filter->log = (record->flags & LPR_MANIFEST_SECCOMP_FILTER_LOG) != 0;
        filter->prev = chain;
        filter->depth = (chain ? chain->depth : 0) + 1u;
        filter->path_insns = (chain ? chain->path_insns : 0) + len;
        chain = filter;
        offset += sizeof(*record) + prog_bytes;
    }
    if (offset != bytes) goto fail;
    mark_used();
    __atomic_store_n(&state->seccomp_filter, chain, __ATOMIC_RELEASE);
    __atomic_store_n(&state->seccomp_mode, LPR_SECCOMP_MODE_FILTER, __ATOMIC_RELEASE);
    return 0;
fail:
    filter_put(chain);
    return -1;
}

struct status_scan {
    uint64_t guest_tid;
    uint32_t mode;
    uint32_t filters;
    int found;
};

static void status_visit(lpr_signal_thread_state_t *state, uint32_t tid, void *raw)
{
    struct status_scan *scan = raw;
    /* The TID translation takes its own locks; seccomp_lock stays a leaf. */
    if (scan->found || lpr_linux_guest_tid_of(tid) != (int64_t)scan->guest_tid) return;
    lpr_state_lock(&seccomp_lock);
    scan->mode = state->seccomp_mode;
    scan->filters = state->seccomp_filter ? state->seccomp_filter->depth : 0u;
    lpr_state_unlock(&seccomp_lock);
    scan->found = 1;
}

int lpr_seccomp_status(uint64_t guest_tid, uint32_t *mode, uint32_t *filters)
{
    struct status_scan scan = { .guest_tid = guest_tid };
    lpr_signal_thread_for_each(status_visit, &scan);
    *mode = scan.mode;
    *filters = scan.filters;
    return scan.found ? 0 : -1;
}

/* Native fork copies memory, not threads. Held across the copy, the lock
 * makes it a coherent snapshot: no TSYNC is half applied in it. */
void lpr_seccomp_fork_lock(void)
{
    lpr_state_lock(&seccomp_lock);
}

void lpr_seccomp_fork_unlock(void)
{
    lpr_state_unlock(&seccomp_lock);
}

static void drop_sibling(lpr_signal_thread_state_t *state, uint32_t tid, void *self)
{
    (void)tid;
    if (state == self) return;
    const struct lpr_seccomp_filter *filter = state->seccomp_filter;
    state->seccomp_filter = 0;
    state->seccomp_mode = LPR_SECCOMP_MODE_DISABLED;
    filter_put(filter);
}

void lpr_seccomp_after_fork_child(lpr_signal_thread_state_t *self)
{
    /* The copied lock word was the forking thread's own. */
    seccomp_lock = 0;
    /* Creators hold the fork lock until their thread has adopted, so no
     * pending creation is copied; drop any that would be all the same. */
    for (struct lpr_seccomp_pending *p = pending_head; p; p = p->next) {
        filter_put(p->filter);
        p->filter = 0;
    }
    pending_head = 0;
    /* The siblings' references, in this copy, have no thread to own them.
     * The surviving thread keeps its own: fork inherits the chain. */
    lpr_signal_thread_for_each(drop_sibling, self);
}

void lpr_seccomp_thread_exiting(void)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&seccomp_lock);
    state->seccomp_exiting = 1;
    lpr_state_unlock(&seccomp_lock);
}

void lpr_seccomp_thread_retire(struct lpr_signal_thread_state *state, volatile uint32_t *tid)
{
    lpr_state_lock(&seccomp_lock);
    const struct lpr_seccomp_filter *filter = state->seccomp_filter;
    lpr_memset(state, 0, sizeof(*state));
    __atomic_store_n(tid, 0u, __ATOMIC_RELEASE);
    lpr_state_unlock(&seccomp_lock);
    filter_put(filter);
}

#else

/* No seccomp without isolation: an exec has nothing to carry, and an image
 * handed a seccomp state it cannot enforce must not run. */
int lpr_seccomp_exec_hold(struct lpr_seccomp_exec *exec)
{
    lpr_memset(exec, 0, sizeof(*exec));
    return 0;
}
void lpr_seccomp_exec_write(const struct lpr_seccomp_exec *exec, uint8_t *section)
{
    (void)exec;
    (void)section;
}
void lpr_seccomp_exec_release(struct lpr_seccomp_exec *exec) { (void)exec; }
int lpr_seccomp_inherit(uint64_t mode, const uint8_t *section, uint64_t filter_count,
    uint64_t bytes)
{
    (void)section;
    return mode || filter_count || bytes ? -1 : 0;
}
int lpr_seccomp_status(uint64_t guest_tid, uint32_t *mode, uint32_t *filters)
{
    /* As a kernel without CONFIG_SECCOMP: no Seccomp lines at all. */
    (void)guest_tid;
    *mode = 0;
    *filters = 0;
    return -1;
}
void lpr_seccomp_clone_begin(struct lpr_seccomp_pending *pending) { (void)pending; }
void lpr_seccomp_clone_abort(struct lpr_seccomp_pending *pending) { (void)pending; }
void lpr_seccomp_clone_adopt(struct lpr_seccomp_pending *pending) { (void)pending; }
void lpr_seccomp_thread_exiting(void) {}
void lpr_seccomp_fork_lock(void) {}
void lpr_seccomp_fork_unlock(void) {}
void lpr_seccomp_after_fork_child(lpr_signal_thread_state_t *self) { (void)self; }

void lpr_seccomp_thread_retire(struct lpr_signal_thread_state *state, volatile uint32_t *tid)
{
    lpr_memset(state, 0, sizeof(*state));
    __atomic_store_n(tid, 0u, __ATOMIC_RELEASE);
}

#endif
