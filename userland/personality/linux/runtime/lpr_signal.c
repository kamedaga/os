#include "lpr_clock.h"
#include "lpr_mincore.h"
#include "lpr_filed_internal.h"
#include <personality/lpr_signal_stack.h>
#include "lpr_wait_trace.h"
#include "lpr_vsyscall.h"
#include "lpr_entry_stack.h"
#include "lpr_fault_diag.h"
#include "lpr_isolation.h"
#include "lpr_seccomp.h"

/* Starts set and is only trusted once the kernel has accepted the address:
 * the safe direction is to ask when we do not know.  A stale 1 costs one
 * syscall; a stale 0 drops a signal and hangs the process. */
static volatile uint32_t lpr_native_pending_hint = 1;
static int lpr_native_pending_hint_active;

void lpr_linux_signal_hint_reset_for_fork_child(void)
{
    /* The child's principal has no hint address registered yet, and the
     * inherited word may read 0. */
    lpr_native_pending_hint = 1;
    lpr_native_pending_hint_active = 0;
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    state->native_pending_hint = 1;
    state->native_pending_hint_active = 0;
}

void lpr_linux_register_thread_signal_hint(lpr_signal_thread_state_t *state)
{
    if (state == 0 || state->native_pending_hint_active) return;
    /* Register a slot owned by this thread. Its storage stays mapped until
     * process teardown, so a delayed kernel publication is only a stale 1. */
    state->native_pending_hint = 1;
    if (lpr_pacha_syscall2(
            PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
            PACHAOS_PROCESS_SIGNAL_CTL_SET_THREAD_PENDING_HINT,
            (uint64_t)(uintptr_t)&state->native_pending_hint) == PACHAOS_SYSCALL_OK)
        state->native_pending_hint_active = 1;
}

enum {
    LPR_SIGNAL_FRAME_MAGIC = 0x5349474652414d45ull,
    LPR_SIGNAL_RED_ZONE = 128,
    LPR_GREG_R8 = 0,
    LPR_GREG_R9 = 1,
    LPR_GREG_R10 = 2,
    LPR_GREG_R11 = 3,
    LPR_GREG_R12 = 4,
    LPR_GREG_R13 = 5,
    LPR_GREG_R14 = 6,
    LPR_GREG_R15 = 7,
    LPR_GREG_RDI = 8,
    LPR_GREG_RSI = 9,
    LPR_GREG_RBP = 10,
    LPR_GREG_RBX = 11,
    LPR_GREG_RDX = 12,
    LPR_GREG_RAX = 13,
    LPR_GREG_RCX = 14,
    LPR_GREG_RSP = 15,
    LPR_GREG_RIP = 16,
    LPR_GREG_EFL = 17,
    LPR_GREG_CSGSFS = 18,
};

typedef struct lpr_pacha_trap_frame {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rbp;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} lpr_pacha_trap_frame_t;

typedef struct lpr_pacha_signal_frame {
    uint64_t magic;
    uint32_t size;
    uint32_t signo;
    /* Interrupted PKRU; native RETURN restores it with the GPRs/XState. */
    uint64_t pkru;
    uint64_t xstate_features;
    lpr_pacha_trap_frame_t context;
    unsigned char x_state[832];
} lpr_pacha_signal_frame_t;

typedef struct lpr_linux_siginfo {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    uint32_t reserved0;
    uint64_t payload[14];
} lpr_linux_siginfo_t;

typedef struct lpr_linux_stack {
    uint64_t ss_sp;
    uint32_t ss_flags;
    uint32_t reserved0;
    uint64_t ss_size;
} lpr_linux_stack_t;

typedef struct lpr_linux_mcontext {
    uint64_t gregs[23];
    uint64_t fpregs;
    uint64_t reserved[8];
} lpr_linux_mcontext_t;

typedef struct lpr_linux_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    lpr_linux_stack_t uc_stack;
    lpr_linux_mcontext_t uc_mcontext;
    uint64_t uc_sigmask[16];
    unsigned char fpregs_mem[512];
} lpr_linux_ucontext_t;

typedef struct lpr_linux_signal_frame {
    uint64_t magic;
    uint64_t signo;
    uint64_t handler;
    uint64_t old_mask;
    lpr_pacha_signal_frame_t native;
    lpr_linux_siginfo_t info;
    lpr_linux_ucontext_t ucontext;
} lpr_linux_signal_frame_t;

_Static_assert(sizeof(lpr_pacha_trap_frame_t) == 160, "Pacha signal trap frame size");
_Static_assert(sizeof(lpr_pacha_signal_frame_t) == PACHAOS_PROCESS_SIGNAL_FRAME_SIZE, "Pacha signal frame size");
_Static_assert(__builtin_offsetof(lpr_pacha_signal_frame_t, size) == PACHAOS_PROCESS_SIGNAL_FRAME_SIZE_OFFSET &&
    __builtin_offsetof(lpr_pacha_signal_frame_t, signo) == PACHAOS_PROCESS_SIGNAL_FRAME_SIGNO_OFFSET &&
    __builtin_offsetof(lpr_pacha_signal_frame_t, pkru) == PACHAOS_PROCESS_SIGNAL_FRAME_PKRU_OFFSET &&
    __builtin_offsetof(lpr_pacha_signal_frame_t, xstate_features) == PACHAOS_PROCESS_SIGNAL_FRAME_XSTATE_FEATURES_OFFSET,
    "Pacha signal frame header layout");
_Static_assert(LPR_NATIVE_SIGNAL_RED_ZONE_BYTES == LPR_SIGNAL_RED_ZONE, "native signal red zone size");
_Static_assert(LPR_NATIVE_SIGNAL_FRAME_BYTES == PACHAOS_PROCESS_SIGNAL_FRAME_SIZE, "native signal frame layout size");
_Static_assert(LPR_NATIVE_SIGNAL_RUNTIME_STACK_BYTES == PACHAOS_PROCESS_SIGNAL_RUNTIME_STACK_SIZE, "native signal runtime stack size");
_Static_assert(sizeof(lpr_linux_siginfo_t) == 128, "Linux siginfo size");
_Static_assert(sizeof(lpr_linux_mcontext_t) == 256, "Linux mcontext size");
_Static_assert(sizeof(lpr_linux_ucontext_t) == 936, "Linux ucontext size");
_Static_assert(offsetof(lpr_linux_signal_frame_t, handler) == 16, "signal handler offset");
_Static_assert(offsetof(lpr_linux_signal_frame_t, info) == 1056, "signal info offset");
_Static_assert(offsetof(lpr_linux_signal_frame_t, ucontext) == 1184, "signal ucontext offset");
_Static_assert(sizeof(lpr_linux_signal_frame_t) == 2120, "Linux signal frame size");
_Static_assert(
    PACHAOS_PROCESS_SIGNAL_RUNTIME_STACK_SIZE >
        sizeof(lpr_linux_signal_frame_t) + LPR_SIGNAL_RED_ZONE,
    "native signal runtime stack must not overlap the Linux signal frame");

extern void lpr_async_signal_entry(void);
extern void lpr_fault_entry(void);
extern void lpr_signal_enter_handler(void);
extern void lpr_async_signal_restorer(void);
extern void lpr_syscall_entry(void);
extern char lpr_runtime_text_start[];
extern char lpr_runtime_text_end[];

#include "lpr_fault_diag.inc"

#if defined(LPR_SIGNAL_SOURCE_DIAG) && LPR_SIGNAL_SOURCE_DIAG
static char *lpr_signal_diag_append_text(
    char *out, const char *end, const char *text)
{
    while (out < end && text != 0 && *text != '\0') {
        *out++ = *text++;
    }
    return out;
}

static char *lpr_signal_diag_append_u64(
    char *out, const char *end, uint64_t value)
{
    char digits[20];
    uint64_t count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10u));
        value /= 10u;
    } while (value != 0 && count < sizeof(digits));
    while (out < end && count != 0) {
        *out++ = digits[--count];
    }
    return out;
}

void lpr_signal_source_diag(
    const char *source, uint32_t sig, uint64_t arg0, uint64_t arg1)
{
    char line[320];
    char *out = line;
    const char *end = line + sizeof(line);
    out = lpr_signal_diag_append_text(out, end, "[lpr-signal-source] source=");
    out = lpr_signal_diag_append_text(out, end, source);
    out = lpr_signal_diag_append_text(out, end, " native_pid=");
    out = lpr_signal_diag_append_u64(
        out, end, (uint64_t)lpr_pacha_syscall0(PACHAOS_SYSCALL_GETPID));
    out = lpr_signal_diag_append_text(out, end, " native_tid=");
    out = lpr_signal_diag_append_u64(
        out, end, (uint64_t)lpr_pacha_syscall0(PACHAOS_SYSCALL_GETTID));
    out = lpr_signal_diag_append_text(out, end, " linux_pid=");
    out = lpr_signal_diag_append_u64(out, end, (uint64_t)lpr_linux_current_pid);
    out = lpr_signal_diag_append_text(out, end, " signal=");
    out = lpr_signal_diag_append_u64(out, end, sig);
    out = lpr_signal_diag_append_text(out, end, " arg0=");
    out = lpr_signal_diag_append_u64(out, end, arg0);
    out = lpr_signal_diag_append_text(out, end, " arg1=");
    out = lpr_signal_diag_append_u64(out, end, arg1);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}
#else
void lpr_signal_source_diag(
    const char *source, uint32_t sig, uint64_t arg0, uint64_t arg1)
{
    (void)source;
    (void)sig;
    (void)arg0;
    (void)arg1;
}
#endif

static int lpr_signal_sp_on_altstack(uint64_t rsp)
{
    if ((lpr_linux_altstack_flags & LPR_LINUX_SS_DISABLE) != 0 ||
        lpr_linux_altstack_sp == 0 || lpr_linux_altstack_size == 0 ||
        lpr_linux_altstack_sp > UINT64_MAX - lpr_linux_altstack_size)
    {
        return 0;
    }
    const uint64_t end = lpr_linux_altstack_sp + lpr_linux_altstack_size;
    return rsp >= lpr_linux_altstack_sp && rsp < end;
}

int64_t lpr_linux_register_thread_signal_runtime(lpr_signal_thread_state_t *state, int process_owner)
{
    if (state->async_registered) return PACHAOS_SYSCALL_OK;
    uint64_t base, size;
    lpr_entry_stack_async_range(&base, &size);
    /* Unlike native fiber runtimes, LPR must never use caller-stack delivery:
     * the interrupted Linux stack may be a 2 KiB Go goroutine stack. */
    if (!base || !size) return -LPR_LINUX_ENOMEM;
    const struct pachaos_signal_registration registration = {
        .entry = (uintptr_t)lpr_async_signal_entry,
        .inhibit_start = (uintptr_t)lpr_runtime_text_start,
        .inhibit_end = (uintptr_t)lpr_runtime_text_end,
        .inhibit_secondary_start = LPR_ZPOLINE_PAGE_VA,
        .inhibit_secondary_end = LPR_ZPOLINE_PAGE_VA + LPR_ZPOLINE_PAGE_SIZE,
        .scratch_base = base, .scratch_size = size,
        .flags = process_owner ? PACHAOS_SIGNAL_REGISTRATION_PROCESS_OWNER : 0,
    };
    _Static_assert(sizeof(registration) == 64, "native signal registration ABI");
    const int64_t status = lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_REGISTER, (uintptr_t)&registration);
    if (!status) state->async_registered = 1;
    return status;
}

void lpr_linux_signal_runtime_init(void)
{
    /* Runs on the way in from every intercepted Linux syscall, so the early
     * exit has to come first: claiming the slot needs the tid, and asking the
     * kernel for it is a real syscall on a value that cannot change while the
     * thread lives.  Threads that appear after registration already claim
     * their slot in lpr_clone_thread_bootstrap(), and a fork child clears
     * runtime_registered, so its first syscall still comes through here. */
    if (lpr_linux_signal_runtime_registered) {
        /* A lone thread can reuse its published slot without GETTID. Keep
         * the frame pointer valid even if an async signal arrives mid-call.
         * The 1->2 and 2->1 transitions invalidate or bypass this shortcut. */
        if (__atomic_load_n(&lpr_state.thread_count, __ATOMIC_ACQUIRE) == 1u) {
            lpr_signal_thread_state_t *state = lpr_signal_thread_state_single_cached();
            if (state == 0) {
                state = lpr_signal_thread_state_current();
                lpr_signal_thread_state_single_publish(state);
            }
            const struct lpr_linux_user_frame *frame = lpr_current_linux_user_frame();
            if (frame != 0)
                ((struct lpr_linux_user_frame *)frame)->runtime_signal_state =
                    (uint64_t)(uintptr_t)state;
        } else {
            (void)lpr_signal_thread_state_current();
        }
        return;
    }
    lpr_signal_thread_state_prepare_current();
    lpr_linux_fault_runtime_init();
    const int64_t status = lpr_linux_register_thread_signal_runtime(
        lpr_signal_thread_state_current(), 1);
    if (status != PACHAOS_SYSCALL_OK) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
        for (;;) {}
    }
    if (status == PACHAOS_SYSCALL_OK) {
        lpr_signal_thread_state_t *single_state = lpr_signal_thread_state_current();
        lpr_linux_register_thread_signal_hint(single_state);
        if (__atomic_load_n(&lpr_state.thread_count, __ATOMIC_ACQUIRE) == 1u)
            lpr_signal_thread_state_single_publish(single_state);
        /* Best effort: the hint only removes a syscall.  Letting it gate
         * registration would turn an optimisation failure into a runtime that
         * re-registers on every syscall.  Without it every intercepted Linux
         * syscall ends in DELIVER_PENDING_FRAME, a full kernel round trip that
         * almost always finds nothing. */
        if (lpr_pacha_syscall2(
                PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
                PACHAOS_PROCESS_SIGNAL_CTL_SET_PENDING_HINT,
                (uint64_t)(uintptr_t)&lpr_native_pending_hint) ==
            PACHAOS_SYSCALL_OK)
        {
            lpr_native_pending_hint_active = 1;
        }
        const uint64_t native_mask =
            lpr_linux_signal_mask & ~lpr_signalfd_union_mask();
        if (lpr_pacha_syscall2(
                PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
                PACHAOS_PROCESS_SIGNAL_CTL_SET_MASK,
                native_mask) == PACHAOS_SYSCALL_OK)
        {
            lpr_linux_signal_runtime_registered = 1;
        }
    }
}

void lpr_linux_fault_runtime_init(void)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    // Native fork snapshots the address space and these ownership records
    // together. Exclude it from allocation through publication, and from
    // unregistration through unmap/withdrawal; a stale copied VA is not a
    // capability to unmap a sibling's stack in the child.
    lpr_state_lock(&lpr_state.signal.fault_registry_lock);
    if (state->fault_registered) {
        lpr_state_unlock(&lpr_state.signal.fault_registry_lock);
        return;
    }
    if (!state->fault_stack) {
        const int64_t stack = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP, 0, 0,
            LPR_SIGNAL_FAULT_STACK_BYTES, PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
            PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
        if (stack < 4096) {
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
            for (;;) {}
        }
        state->fault_stack = (uint64_t)stack;
    }
    if (lpr_pacha_syscall4(PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_REGISTER_FAULT, (uintptr_t)lpr_fault_entry,
        state->fault_stack, LPR_SIGNAL_FAULT_STACK_BYTES) != PACHAOS_SYSCALL_OK) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
        for (;;) {}
    }
    state->fault_registered = 1;
    lpr_entry_stack_set_fault_stack(state->fault_stack, LPR_SIGNAL_FAULT_STACK_BYTES);
    lpr_state_unlock(&lpr_state.signal.fault_registry_lock);
}

void lpr_linux_fault_runtime_destroy(void)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_state_lock(&lpr_state.signal.fault_registry_lock);
    if (state->fault_registered && lpr_pacha_syscall4(PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_REGISTER_FAULT, 0, 0, 0) != PACHAOS_SYSCALL_OK) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
        for (;;) {}
    }
    state->fault_registered = 0;
    lpr_entry_stack_set_fault_stack(0, 0);
    if (state->fault_stack) {
        if (lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, state->fault_stack,
            LPR_SIGNAL_FAULT_STACK_BYTES) != PACHAOS_SYSCALL_OK) {
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
            for (;;) {}
        }
        state->fault_stack = 0;
    }
    lpr_state_unlock(&lpr_state.signal.fault_registry_lock);
}

int64_t lpr_linux_sync_native_signal_mask(void)
{
    lpr_linux_signal_runtime_init();
    const uint64_t native_mask =
        lpr_linux_signal_mask & ~lpr_signalfd_union_mask();
    const int64_t status = lpr_pacha_syscall2(
        PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_SET_MASK,
        native_mask);
    return status == PACHAOS_SYSCALL_OK ? 0 : lpr_pacha_status_to_errno(status);
}

static int64_t lpr_linux_set_native_signal_mask(uint64_t native_mask)
{
    lpr_linux_signal_runtime_init();
    const int64_t status = lpr_pacha_syscall2(
        PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_SET_MASK,
        native_mask);
    return status == PACHAOS_SYSCALL_OK ?
        0 : lpr_pacha_status_to_errno(status);
}

static _Noreturn void lpr_native_signal_return(lpr_pacha_signal_frame_t *frame)
{
#if LPR_ISOLATION_ENABLED
    /* A signal-size frame always resumes guest code: an async delivery
     * interrupts only the guest, and the guest edits sigreturn frames. The
     * kernel reads a private copy, so another guest thread cannot change it
     * after this point, and the source (the delivery slot, or a body on the
     * guest stack) is consumed. A fault-size frame must be returned from the
     * slot the kernel delivered it at; its caller sets the PKRU. */
    lpr_pacha_signal_frame_t resumed;
    if (frame->size == PACHAOS_PROCESS_SIGNAL_FRAME_SIZE) {
        lpr_memcpy(&resumed, frame, sizeof(resumed));
        __atomic_store_n(&frame->magic, 0, __ATOMIC_RELAXED);
        resumed.pkru = LPR_ISOLATION_GUEST_PKRU;
        frame = &resumed;
    }
#endif
    // SIGNAL_CTL_RETURN replaces the current native trap frame and therefore
    // abandons the current LPR dispatch stack instead of returning here.
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_PROCESS_SIGNAL_CTL,
        PACHAOS_PROCESS_SIGNAL_CTL_RETURN,
        (uint64_t)(uintptr_t)frame);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
    for (;;) {
    }
}

static void lpr_linux_sigwait_info_fill(uint64_t info_raw, uint32_t sig)
{
    if (info_raw == 0) return;
    lpr_linux_siginfo_t *info =
        (lpr_linux_siginfo_t *)(uintptr_t)info_raw;
    lpr_memset(info, 0, sizeof(*info));
    info->si_signo = (int32_t)sig;
}

static void lpr_linux_sigwait_clear(lpr_signal_thread_state_t *state)
{
    state->sigwait_set = 0;
    state->sigwait_info = 0;
    state->sigwait_deadline_ns = 0;
    state->sigwait_deadline_finite = 0;
    __atomic_store_n(&state->sigwait_active, 0u, __ATOMIC_RELEASE);
}

static int64_t lpr_linux_sigwait_finish(int64_t result, uint32_t sig)
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    const uint64_t info_raw = state->sigwait_info;
    lpr_linux_sigwait_clear(state);
    const int64_t restore_status = lpr_linux_sync_native_signal_mask();
    if (restore_status != 0) return restore_status;
    if (sig != 0) lpr_linux_sigwait_info_fill(info_raw, sig);
    return result;
}

static uint32_t lpr_linux_sigwait_take_pending(uint64_t wait_set)
{
    for (;;) {
        const uint64_t local_ready =
            lpr_linux_pending_signal_mask & wait_set;
        const uint64_t shared_pending = __atomic_load_n(
            &lpr_state.signal.signalfd_pending_mask,
            __ATOMIC_ACQUIRE);
        const uint64_t ready = local_ready | (shared_pending & wait_set);
        if (ready == 0) return 0;
        const uint32_t sig = (uint32_t)__builtin_ctzll(ready) + 1u;
        const uint64_t bit = lpr_linux_signal_bit(sig);
        if ((local_ready & bit) != 0) {
            lpr_linux_pending_signal_mask &= ~bit;
            return sig;
        }
        uint64_t expected = shared_pending;
        if (__atomic_compare_exchange_n(
                &lpr_state.signal.signalfd_pending_mask,
                &expected,
                shared_pending & ~bit,
                0,
                __ATOMIC_ACQ_REL,
                __ATOMIC_ACQUIRE))
        {
            return sig;
        }
    }
}

int64_t lpr_linux_rt_sigtimedwait(
    uint64_t set_raw,
    uint64_t info_raw,
    uint64_t timeout_raw,
    uint64_t sigsetsize, unsigned *wait_not_ready __attribute__((unused)))
{
    lpr_signal_thread_state_t *state = lpr_signal_thread_state_current();
    lpr_wait_deadline_t deadline;

    if (__atomic_load_n(&state->sigwait_active, __ATOMIC_ACQUIRE) == 0u) {
        if (set_raw == 0) return -LPR_LINUX_EFAULT;
        if (sigsetsize != sizeof(uint64_t)) return -LPR_LINUX_EINVAL;

        const uint64_t wait_set =
            *(const uint64_t *)(uintptr_t)set_raw &
            ~lpr_linux_unblockable_signal_mask();
        const uint32_t pending = lpr_linux_sigwait_take_pending(wait_set);
        if (pending != 0) {
            lpr_linux_sigwait_info_fill(info_raw, pending);
            return pending;
        }

        if (timeout_raw == 0) {
            lpr_memset(&deadline, 0, sizeof(deadline));
        } else {
            const lpr_linux_timespec_t *timeout =
                (const lpr_linux_timespec_t *)(uintptr_t)timeout_raw;
            if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
                timeout->tv_nsec >= 1000000000ll)
            {
                return -LPR_LINUX_EINVAL;
            }
            uint64_t timeout_ns = UINT64_MAX;
            if ((uint64_t)timeout->tv_sec <=
                (UINT64_MAX - (uint64_t)timeout->tv_nsec) / 1000000000ull)
            {
                timeout_ns =
                    (uint64_t)timeout->tv_sec * 1000000000ull +
                    (uint64_t)timeout->tv_nsec;
            }
            const int64_t deadline_status =
                lpr_wait_deadline_init_ns(&deadline, timeout_ns);
            if (deadline_status != 0) return deadline_status;
        }

        state->sigwait_set = wait_set;
        state->sigwait_info = info_raw;
        state->sigwait_deadline_ns = deadline.expires_ns;
        state->sigwait_deadline_finite = deadline.finite;
        __atomic_store_n(&state->sigwait_active, 1u, __ATOMIC_RELEASE);

        const uint64_t native_mask =
            (lpr_linux_signal_mask & ~lpr_signalfd_union_mask()) &
            ~wait_set;
        const int64_t mask_status =
            lpr_linux_set_native_signal_mask(native_mask);
        if (mask_status != 0) {
            lpr_linux_sigwait_clear(state);
            return mask_status;
        }

        const uint32_t rescanned =
            lpr_linux_sigwait_take_pending(wait_set);
        if (rescanned != 0)
            return lpr_linux_sigwait_finish(rescanned, rescanned);

        /* SET_MASK can expose a signal that was already pending in the native
         * scheduler.  Ask the existing return-frame bridge to claim it before
         * deciding that a zero timeout has expired.  A matching signal is
         * completed in lpr_linux_async_signal_prepare(). */
        lpr_linux_deliver_native_pending_frame_after_wait(-LPR_LINUX_EINTR, wait_not_ready);
    } else {
        deadline.expires_ns = state->sigwait_deadline_ns;
        deadline.finite = (uint8_t)state->sigwait_deadline_finite;
        lpr_memset(deadline.reserved, 0, sizeof(deadline.reserved));
    }

    for (;;) {
        const uint32_t pending =
            lpr_linux_sigwait_take_pending(state->sigwait_set);
        if (pending != 0)
            return lpr_linux_sigwait_finish(pending, pending);

        int expired = 0;
        int64_t status = lpr_wait_deadline_expired(&deadline, &expired);
        if (status != 0)
            return lpr_linux_sigwait_finish(status, 0);
        if (expired)
            return lpr_linux_sigwait_finish(-LPR_LINUX_EAGAIN, 0);

        lpr_wait_graph_t graph;
        lpr_wait_graph_init(&graph);
        status = lpr_wait_graph_block(&graph, &deadline, wait_not_ready);
        if (status == LPR_WAIT_RESTART_SYSCALL) {
            const uint32_t rescanned =
                lpr_linux_sigwait_take_pending(state->sigwait_set);
            if (rescanned != 0)
                return lpr_linux_sigwait_finish(rescanned, rescanned);
            return LPR_WAIT_RESTART_SYSCALL;
        }
        if (status != 0)
            return lpr_linux_sigwait_finish(status, 0);
    }
}

void lpr_linux_deliver_native_pending_frame_after_wait(
    int64_t interrupted_result, unsigned *wait_not_ready)
{
    struct lpr_linux_user_frame *interrupted_frame =
        (struct lpr_linux_user_frame *)lpr_current_linux_user_frame();
    if (interrupted_frame == 0) return;
    lpr_signal_thread_state_t *state = interrupted_frame->runtime_signal_state ?
        (lpr_signal_thread_state_t *)(uintptr_t)interrupted_frame->runtime_signal_state : 0;
    const int thread_hint = state != 0 && state->native_pending_hint_active;
    /* A registered thread slot may be cleared by its owner. The older
     * process-wide word is only safe to clear while no sibling can own a
     * pending signal; otherwise a sibling's publication could be lost. */
    const int use_hint = thread_hint || (lpr_native_pending_hint_active &&
        __atomic_load_n(&lpr_state.thread_count, __ATOMIC_ACQUIRE) <= 1u);
    volatile uint32_t *hint = thread_hint ? &state->native_pending_hint :
        &lpr_native_pending_hint;
    /* The interrupting kernel pending bit precedes the wake, but its hint
     * copyout runs after the wake. A resumed wait can therefore see 0 before
     * publication: skipping the query here would consume that interruption
     * and let the dispatcher re-wait forever. EINTR must query the kernel;
     * only ordinary completions may take the advisory-zero fast path. */
    if (use_hint && !(wait_not_ready && *wait_not_ready) &&
        interrupted_result != -LPR_LINUX_EINTR &&
        *hint == 0) return;
    /* Cleared before the ask: a signal queued while the syscall runs makes the
     * kernel set it again, so nothing is lost. */
    if (use_hint) *hint = 0;
    if (wait_not_ready) *wait_not_ready = 0;
    const uint64_t saved_rax = interrupted_frame->rax;
    interrupted_frame->rax = (uint64_t)interrupted_result;
    lpr_wait_trace_record(7, saved_rax, (uint64_t)(uintptr_t)hint);
    // A successful DELIVER_PENDING_FRAME redirects directly to the native
    // signal entry, so the interrupted dispatch and its stack-local frame
    // anchor are abandoned together.
    /* The kernel snapshots live XState. Restore the interrupted Linux FP
     * image immediately before the native transition, without a C callee
     * being allowed to clobber it in between. */
    extern int64_t lpr_deliver_pending_frame(const struct lpr_linux_user_frame *, uint64_t);
    (void)lpr_deliver_pending_frame(interrupted_frame, interrupted_frame->fp_state);
    lpr_wait_trace_record(8, saved_rax, (uint64_t)interrupted_result);
    // Reached only when no signal frame was installed.
    interrupted_frame->rax = saved_rax;
}

void lpr_linux_deliver_native_pending_frame(int64_t interrupted_result)
{
    lpr_linux_deliver_native_pending_frame_after_wait(interrupted_result, 0);
}

static void lpr_signal_context_to_linux(
    const lpr_pacha_signal_frame_t *native,
    lpr_linux_ucontext_t *ucontext)
{
    const lpr_pacha_trap_frame_t *context = &native->context;
    uint64_t *gregs = ucontext->uc_mcontext.gregs;
    gregs[LPR_GREG_R8] = context->r8;
    gregs[LPR_GREG_R9] = context->r9;
    gregs[LPR_GREG_R10] = context->r10;
    gregs[LPR_GREG_R11] = context->r11;
    gregs[LPR_GREG_R12] = context->r12;
    gregs[LPR_GREG_R13] = context->r13;
    gregs[LPR_GREG_R14] = context->r14;
    gregs[LPR_GREG_R15] = context->r15;
    gregs[LPR_GREG_RDI] = context->rdi;
    gregs[LPR_GREG_RSI] = context->rsi;
    gregs[LPR_GREG_RBP] = context->rbp;
    gregs[LPR_GREG_RBX] = context->rbx;
    gregs[LPR_GREG_RDX] = context->rdx;
    gregs[LPR_GREG_RAX] = context->rax;
    gregs[LPR_GREG_RCX] = context->rcx;
    gregs[LPR_GREG_RSP] = context->rsp;
    gregs[LPR_GREG_RIP] = context->rip;
    gregs[LPR_GREG_EFL] = context->rflags;
    gregs[LPR_GREG_CSGSFS] = context->cs;
    ucontext->uc_mcontext.fpregs = (uint64_t)(uintptr_t)ucontext->fpregs_mem;
    lpr_memcpy(ucontext->fpregs_mem, native->x_state, sizeof(ucontext->fpregs_mem));
}

static void lpr_signal_context_from_linux(
    lpr_pacha_signal_frame_t *native,
    const lpr_linux_ucontext_t *ucontext)
{
    lpr_pacha_trap_frame_t *context = &native->context;
    const uint64_t *gregs = ucontext->uc_mcontext.gregs;
    context->r8 = gregs[LPR_GREG_R8];
    context->r9 = gregs[LPR_GREG_R9];
    context->r10 = gregs[LPR_GREG_R10];
    context->r11 = gregs[LPR_GREG_R11];
    context->r12 = gregs[LPR_GREG_R12];
    context->r13 = gregs[LPR_GREG_R13];
    context->r14 = gregs[LPR_GREG_R14];
    context->r15 = gregs[LPR_GREG_R15];
    context->rdi = gregs[LPR_GREG_RDI];
    context->rsi = gregs[LPR_GREG_RSI];
    context->rbp = gregs[LPR_GREG_RBP];
    context->rbx = gregs[LPR_GREG_RBX];
    context->rdx = gregs[LPR_GREG_RDX];
    context->rax = gregs[LPR_GREG_RAX];
    context->rcx = gregs[LPR_GREG_RCX];
    context->rsp = gregs[LPR_GREG_RSP];
    context->rip = gregs[LPR_GREG_RIP];
    context->rflags = gregs[LPR_GREG_EFL];
    lpr_memcpy(native->x_state, ucontext->fpregs_mem, sizeof(ucontext->fpregs_mem));
}

static void *lpr_signal_prepare(void *native_raw, uint64_t stack_top, int synchronous)
{
    lpr_pacha_signal_frame_t *native = (lpr_pacha_signal_frame_t *)native_raw;
    if (native == 0 || native->magic != PACHAOS_PROCESS_SIGNAL_FRAME_MAGIC ||
        native->size != PACHAOS_PROCESS_SIGNAL_FRAME_SIZE ||
        native->xstate_features != PACHAOS_PROCESS_SIGNAL_XSTATE_FEATURE_MASK ||
        native->signo == 0 || native->signo > LPR_LINUX_SIGNAL_MAX)
    {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
        for (;;) {
        }
    }

    const uint32_t sig = (uint32_t)native->signo;
    /* Log at reception, including signals consumed by sigwait/mask/ignore.
     * Native pending bits carry no sender identity (also true for PDEATHSIG). */
    if (!synchronous && sig == 4)
        lpr_fault_emit(sig, &native->context, 1, 0, 0, 0);
    if (sig != LPR_LINUX_SIGALRM) {
        lpr_signal_source_diag(
            "native-frame",
            sig,
            native->context.rip,
            lpr_linux_sigactions[sig].handler);
    }
    const uint64_t bit = lpr_linux_signal_bit(sig);
    lpr_linux_sigaction_record_t *action = &lpr_linux_sigactions[sig];
    lpr_signal_thread_state_t *thread_state =
        lpr_signal_thread_state_current();
    if (!synchronous && __atomic_load_n(
            &thread_state->sigwait_active,
            __ATOMIC_ACQUIRE) != 0u)
    {
        if ((thread_state->sigwait_set & bit) != 0) {
            const uint64_t info_raw = thread_state->sigwait_info;
            lpr_linux_sigwait_info_fill(info_raw, sig);
            lpr_linux_sigwait_clear(thread_state);
            if (lpr_linux_sync_native_signal_mask() != 0)
                lpr_linux_exit_for_signal(11u);
            native->context.rax = sig;
            lpr_native_signal_return(native);
        }
        if (action->handler == LPR_LINUX_SIG_IGN ||
            (action->handler == LPR_LINUX_SIG_DFL &&
             lpr_linux_default_signal_ignored(sig)))
        {
            /* The native scheduler had to interrupt the current Linux frame
             * before LPR could apply its ignored disposition.  Re-enter the
             * same syscall with its original argument registers and the
             * absolute deadline retained in thread state. */
            native->context.rax = LPR_LINUX_SYS_RT_SIGTIMEDWAIT;
            native->context.rip = (uint64_t)(uintptr_t)lpr_syscall_entry;
            lpr_native_signal_return(native);
        }
        lpr_linux_sigwait_clear(thread_state);
        if (lpr_linux_sync_native_signal_mask() != 0)
            lpr_linux_exit_for_signal(11u);
    }
    uint64_t return_mask = lpr_linux_signal_mask;
    const int restore_wait_mask = lpr_linux_wait_restore_mask_active != 0;
    if (restore_wait_mask) {
        return_mask = lpr_linux_wait_restore_mask;
        lpr_linux_wait_restore_mask_active = 0;
    }
    if ((lpr_linux_signal_mask & bit) != 0) {
        if (!lpr_signalfd_enqueue(sig)) {
            lpr_linux_queue_signal(sig);
        }
        if (restore_wait_mask) {
            lpr_linux_signal_mask = return_mask;
            if (lpr_linux_sync_native_signal_mask() != 0) {
                lpr_linux_exit_for_signal(11u);
            }
        }
        lpr_native_signal_return(native);
    }

    if (action->handler == LPR_LINUX_SIG_IGN ||
        (action->handler == LPR_LINUX_SIG_DFL && lpr_linux_default_signal_ignored(sig)))
    {
        if (restore_wait_mask) {
            lpr_linux_signal_mask = return_mask;
            if (lpr_linux_sync_native_signal_mask() != 0) {
                lpr_linux_exit_for_signal(11u);
            }
        }
        lpr_native_signal_return(native);
    }
    if (action->handler == LPR_LINUX_SIG_DFL) {
        if (lpr_linux_default_signal_stops(sig)) {
            lpr_linux_queue_signal(sig);
            if (restore_wait_mask) {
                lpr_linux_signal_mask = return_mask;
                if (lpr_linux_sync_native_signal_mask() != 0) {
                    lpr_linux_exit_for_signal(11u);
                }
            }
            lpr_native_signal_return(native);
        }
        lpr_linux_exit_for_signal(sig);
    }

    const int already_on_altstack = lpr_signal_sp_on_altstack(native->context.rsp);
    const int altstack_enabled =
        (lpr_linux_altstack_flags & LPR_LINUX_SS_DISABLE) == 0 &&
        lpr_linux_altstack_sp != 0 &&
        lpr_linux_altstack_size >= sizeof(lpr_linux_signal_frame_t) + 16u &&
        lpr_linux_altstack_sp <= UINT64_MAX - lpr_linux_altstack_size;
    int use_altstack = 0;
    if ((action->flags & LPR_LINUX_SA_ONSTACK) != 0 && altstack_enabled && !already_on_altstack) {
        stack_top = lpr_linux_altstack_sp + lpr_linux_altstack_size;
        use_altstack = 1;
    } else {
        if (stack_top <= LPR_SIGNAL_RED_ZONE) {
            lpr_linux_exit_for_signal(11u);
        }
        stack_top -= LPR_SIGNAL_RED_ZONE;
    }
    if (stack_top <= sizeof(lpr_linux_signal_frame_t) + 8u) {
        lpr_linux_exit_for_signal(11u);
    }
    const uint64_t body_va =
        (stack_top - (uint64_t)sizeof(lpr_linux_signal_frame_t)) & ~15ull;
    const uint64_t return_slot_va = body_va - 8u;
    if (use_altstack && return_slot_va < lpr_linux_altstack_sp) {
        lpr_linux_exit_for_signal(11u);
    }
    /* The interrupted RSP and the alternate stack are guest values. */
    if (LPR_ISOLATION_ENABLED &&
        !lpr_guest_range_ok(return_slot_va, sizeof(lpr_linux_signal_frame_t) + 8u))
        lpr_linux_exit_for_signal(11u);

    lpr_linux_signal_frame_t *body =
        (lpr_linux_signal_frame_t *)(uintptr_t)body_va;
    lpr_memset(body, 0, sizeof(*body));
    body->magic = LPR_SIGNAL_FRAME_MAGIC;
    body->signo = sig;
    body->handler = action->handler;
    body->old_mask = return_mask;
    lpr_memcpy(&body->native, native, sizeof(body->native));
    body->info.si_signo = (int32_t)sig;
    body->info.si_code = 0;
    body->ucontext.uc_stack.ss_sp = lpr_linux_altstack_sp;
    body->ucontext.uc_stack.ss_size = lpr_linux_altstack_size;
    body->ucontext.uc_stack.ss_flags = lpr_linux_altstack_flags;
    if (use_altstack || already_on_altstack) {
        body->ucontext.uc_stack.ss_flags |= LPR_LINUX_SS_ONSTACK;
    } else if (!altstack_enabled) {
        body->ucontext.uc_stack.ss_flags |= LPR_LINUX_SS_DISABLE;
    }
    body->ucontext.uc_sigmask[0] = return_mask;
    lpr_signal_context_to_linux(&body->native, &body->ucontext);

    /* Linux libc restorers execute rt_sigreturn with a raw SYSCALL.  LPR
     * cannot delegate to that instruction: executable patching is not
     * guaranteed to discover standalone restorer stubs, and a missed stub
     * would enter the native Pacha syscall table.  Keep the application
     * restorer in the emulated sigaction record, but always return through
     * the LPR restorer that translates the Linux frame to the native one. */
    *(uint64_t *)(uintptr_t)return_slot_va =
        (uint64_t)(uintptr_t)lpr_async_signal_restorer;

    lpr_linux_signal_mask |= action->mask;
    if ((action->flags & LPR_LINUX_SA_NODEFER) == 0) {
        lpr_linux_signal_mask |= bit;
    }
    lpr_linux_signal_mask &= ~lpr_linux_unblockable_signal_mask();
    if (lpr_linux_sync_native_signal_mask() != 0) {
        lpr_linux_exit_for_signal(11u);
    }
    if ((action->flags & LPR_LINUX_SA_RESETHAND) != 0) {
        action->handler = LPR_LINUX_SIG_DFL;
    }
    return body;
}

void *lpr_linux_async_signal_prepare(void *native_raw)
{
    /* The native scratch is reusable as soon as we leave the inhibit range.
     * Put the Linux frame (including its native/XState copy) on the original
     * Linux stack or SA_ONSTACK, and switch RSP there before invoking code. */
    lpr_pacha_signal_frame_t *native = native_raw;
    void *body = lpr_signal_prepare(native_raw, native ? native->context.rsp : 0, 0);
#if LPR_ISOLATION_ENABLED
    /* The body holds its own copy; the slot cannot be entered again. */
    __atomic_store_n(&native->magic, 0, __ATOMIC_RELAXED);
#endif
    return body;
}

static uint32_t lpr_fault_linux_signal(uint64_t vector, uint64_t error_code)
{
    switch (vector) {
    case 0: case 9: case 16: case 19: return 8; // Arithmetic exceptions.
    case 1: case 3: return 5; // Debug / INT3 are traps, not illegal opcodes.
    case 6: return 4;
    case 11: case 12: case 17: return 7; // Segment / alignment bus errors.
    case 14: return error_code & PACHAOS_FAULT_ERROR_BACKING_UNAVAILABLE ? 7 : 11;
    default: return 11;
    }
}

struct lpr_fault_frame {
    lpr_pacha_signal_frame_t signal;
    uint64_t vector, error_code, address;
};

/* Keep the 1 KiB synthetic frame off the diagnostic call chain: the native
 * fault runtime stack is only 4 KiB, including the raw Linux write backend. */
__attribute__((noinline)) static _Noreturn void lpr_fault_enter_linux_handler(
    struct lpr_fault_frame *fault, uint32_t sig)
{
    if (lpr_linux_sigactions[sig].handler == LPR_LINUX_SIG_IGN ||
        (lpr_linux_signal_mask & lpr_linux_signal_bit(sig)))
        lpr_linux_exit_for_signal(sig);
    lpr_pacha_signal_frame_t synthetic;
    lpr_memcpy(&synthetic, &fault->signal, sizeof(synthetic));
    synthetic.size = sizeof(synthetic);
    synthetic.signo = sig;
    lpr_linux_signal_frame_t *body = lpr_signal_prepare(&synthetic,
        synthetic.context.rsp, 1);
    body->info.si_code = sig == 7 ? 2 : fault->vector == 14 && (fault->error_code & 1) ? 2 : 1;
    body->info.payload[0] = fault->address;
    // Complete the ORIGINAL native fault before arbitrary handler code runs.
    // Otherwise a second synchronous fault inside that handler could not be
    // delivered. The ordinary Linux signal frame retains every original GPR
    // and XState byte for rt_sigreturn; only this immediate return is redirected.
    fault->signal.context.rip = (uintptr_t)lpr_signal_enter_handler;
    fault->signal.context.rax = (uintptr_t)body;
    fault->signal.context.rsp = (uintptr_t)body - 8;
#if LPR_ISOLATION_ENABLED
    /* lpr_signal_enter_handler reads only the guest-stack body. */
    fault->signal.pkru = LPR_ISOLATION_GUEST_PKRU;
#endif
    lpr_native_signal_return(&fault->signal);
}

#if LPR_ISOLATION_ENABLED
_Static_assert(__builtin_offsetof(lpr_pacha_signal_frame_t, x_state) % 64u == 0,
    "XSAVE needs a 64-byte aligned area");
extern void lpr_seccomp_capture_xstate(void *area, uint64_t fp_state);
extern unsigned char lpr_seccomp_vsyscall_return[];

/* force_sig_seccomp(SYSCALL, DATA, false) for the guest context in RETURN:
 * SIGSYS, si_code SYS_SECCOMP. A blocked or ignored SIGSYS is forced to its
 * default action, which ends the process (Linux: HANDLER_CURRENT resets the
 * handler and unblocks; the default dumps core). RETURN is the frame to
 * complete: the fault frame itself, or a signal frame built for a syscall. */
static _Noreturn void lpr_signal_seccomp_deliver(lpr_pacha_signal_frame_t *ret,
    int32_t nr, uint32_t data)
{
    enum { SIGSYS = 31, SYS_SECCOMP = 1 };
    lpr_linux_sigaction_record_t *action = &lpr_linux_sigactions[SIGSYS];
    if (action->handler == LPR_LINUX_SIG_IGN ||
        (lpr_linux_signal_mask & lpr_linux_signal_bit(SIGSYS)))
        action->handler = LPR_LINUX_SIG_DFL;
    if (action->handler == LPR_LINUX_SIG_DFL)
        lpr_linux_exit_for_signal(SIGSYS);
    lpr_pacha_signal_frame_t synthetic;
    lpr_memcpy(&synthetic, ret, sizeof(synthetic));
    synthetic.size = PACHAOS_PROCESS_SIGNAL_FRAME_SIZE;
    synthetic.signo = SIGSYS;
    lpr_linux_signal_frame_t *body = lpr_signal_prepare(&synthetic,
        synthetic.context.rsp, 1);
    body->info.si_errno = (int32_t)data;
    body->info.si_code = SYS_SECCOMP;
    /* _sigsys: _call_addr, then _syscall and _arch. */
    body->info.payload[0] = synthetic.context.rip;
    body->info.payload[1] = (uint64_t)(uint32_t)nr |
        (uint64_t)LPR_SECCOMP_AUDIT_ARCH_X86_64 << 32;
    ret->context.rip = (uintptr_t)lpr_signal_enter_handler;
    ret->context.rax = (uintptr_t)body;
    ret->context.rsp = (uintptr_t)body - 8;
    /* lpr_signal_enter_handler reads only the guest-stack body. */
    ret->pkru = LPR_ISOLATION_GUEST_PKRU;
    lpr_native_signal_return(ret);
}

void lpr_linux_seccomp_trap_syscall(const struct lpr_linux_user_frame *frame,
    int32_t nr, uint32_t data)
{
    /* The registers the guest issued the syscall with, as syscall_rollback()
     * leaves them: RAX the number, RCX and R11 what SYSCALL put there. */
    _Alignas(64) lpr_pacha_signal_frame_t native;
    lpr_memset(&native, 0, sizeof(native));
    native.magic = PACHAOS_PROCESS_SIGNAL_FRAME_MAGIC;
    native.size = PACHAOS_PROCESS_SIGNAL_FRAME_SIZE;
    native.signo = 31;
    native.pkru = LPR_ISOLATION_GUEST_PKRU;
    native.xstate_features = PACHAOS_PROCESS_SIGNAL_XSTATE_FEATURE_MASK;
    lpr_pacha_trap_frame_t *context = &native.context;
    context->r15 = frame->r15;
    context->r14 = frame->r14;
    context->r13 = frame->r13;
    context->r12 = frame->r12;
    context->r11 = frame->rflags;
    context->r10 = frame->r10;
    context->r9 = frame->r9;
    context->r8 = frame->r8;
    context->rbp = frame->rbp;
    context->rdi = frame->rdi;
    context->rsi = frame->rsi;
    context->rdx = frame->rdx;
    context->rcx = frame->rip;
    context->rbx = frame->rbx;
    context->rax = frame->rax;
    context->rip = frame->rip;
    context->rflags = frame->rflags;
    context->rsp = frame->rsp;
    uint16_t cs, ss;
    __asm__("mov %%cs, %0" : "=r"(cs));
    __asm__("mov %%ss, %0" : "=r"(ss));
    context->cs = cs;
    context->ss = ss;
    /* The guest's FP/SIMD state: its saved legacy image reloaded, then the
     * live upper halves (the runtime uses legacy SSE only) with it. */
    lpr_seccomp_capture_xstate(native.x_state, frame->fp_state);
    lpr_signal_seccomp_deliver(&native, nr, data);
}
#endif

#if LPR_ISOLATION_ENABLED
/* ISOLATION.md "Faults": the saved PKRU, not RIP, says who faulted. */
static _Noreturn void lpr_isolated_fault(struct lpr_fault_frame *fault)
{
    const uint32_t sig = lpr_fault_linux_signal(fault->vector, fault->error_code);
    const int guest = (fault->signal.pkru & LPR_ISOLATION_GUEST_PKRU) != 0;
    /* RWX memory switches between RW and RX here; the access is retried
     * (the runtime's own writes to it too). */
    if (lpr_isolation_rwx_fault(fault->vector, fault->error_code, fault->address, guest))
        lpr_native_signal_return(&fault->signal);
    if (!guest) {
        /* The runtime's own access: only its recovery points resume. */
        uintptr_t target = lpr_mincore_fault_target(fault->vector,
            fault->error_code, fault->signal.context.rip);
        if (!target)
            target = lpr_clock_copy_fault_target(fault->vector,
                fault->error_code, fault->signal.context.rip);
        if (!target)
            target = lpr_seccomp_copy_fault_target(fault->vector,
                fault->error_code, fault->signal.context.rip);
        if (target) {
            fault->signal.context.rip = target;
            lpr_native_signal_return(&fault->signal);
        }
        /* Its stack and locks belong to the runtime; no guest handler can
         * run on them. */
        lpr_fault_emit(sig, &fault->signal.context, 0,
            fault->vector, fault->error_code, fault->address);
        lpr_linux_exit_for_signal(sig);
    }
    fault->signal.pkru = LPR_ISOLATION_GUEST_PKRU;
    const uintptr_t vsyscall = lpr_vsyscall_fault_target(fault->vector,
        fault->error_code, fault->signal.context.rip);
    if (vsyscall) {
        /* emulate_vsyscall(): seccomp sees getcpu at the vsyscall address. */
        lpr_pacha_trap_frame_t *context = &fault->signal.context;
        const uint64_t args[6] = { context->rdi, context->rsi, context->rdx,
            context->r10, context->r8, context->r9 };
        int64_t result = 0;
        uint32_t data = 0;
        switch (lpr_seccomp_vsyscall(args, &result, &data)) {
        case 0:
            /* The helper touches only guest memory. */
            context->rip = vsyscall;
            break;
        case 1:
            /* Skipped: the emulated RET, run by the guest itself. */
            context->rax = (uint64_t)result;
            context->rip = (uintptr_t)lpr_seccomp_vsyscall_return;
            break;
        default:
            context->rax = 309;
            lpr_signal_seccomp_deliver(&fault->signal, 309, data);
        }
        lpr_native_signal_return(&fault->signal);
    }
    if (sig == 4 || sig == 11 || sig == 7 || sig == 8)
        lpr_fault_emit(sig, &fault->signal.context, 0,
            fault->vector, fault->error_code, fault->address);
    lpr_fault_enter_linux_handler(fault, sig);
}
#endif
_Noreturn void lpr_linux_fault_prepare(void *raw)
{
    struct lpr_fault_frame *fault = raw;
    if (!fault || fault->signal.magic != PACHAOS_PROCESS_SIGNAL_FRAME_MAGIC ||
        fault->signal.size != PACHAOS_PROCESS_FAULT_FRAME_SIZE || fault->signal.signo ||
        fault->signal.xstate_features != PACHAOS_PROCESS_SIGNAL_XSTATE_FEATURE_MASK)
        lpr_linux_exit_for_signal(11);
#if LPR_ISOLATION_ENABLED
    lpr_isolated_fault(fault);
#endif
    const uintptr_t mincore_copy = lpr_mincore_fault_target(fault->vector,
        fault->error_code, fault->signal.context.rip);
    if (mincore_copy) {
        fault->signal.context.rip = mincore_copy;
        lpr_native_signal_return(&fault->signal);
    }
    const uintptr_t clock_copy = lpr_clock_copy_fault_target(fault->vector,
        fault->error_code, fault->signal.context.rip);
    if (clock_copy) {
        fault->signal.context.rip = clock_copy;
        lpr_native_signal_return(&fault->signal);
    }
    const uintptr_t vsyscall = lpr_vsyscall_fault_target(fault->vector,
        fault->error_code, fault->signal.context.rip);
    if (vsyscall) {
        fault->signal.context.rip = vsyscall;
        lpr_native_signal_return(&fault->signal);
    }
    const uint32_t sig = lpr_fault_linux_signal(fault->vector, fault->error_code);
    if (sig == 4 || sig == 11 || sig == 7 || sig == 8)
        lpr_fault_emit(sig, &fault->signal.context, 0,
            fault->vector, fault->error_code, fault->address);
    lpr_fault_enter_linux_handler(fault, sig);
}

_Noreturn void lpr_linux_rt_sigreturn_body(void *body_raw)
{
    lpr_linux_signal_frame_t *body = (lpr_linux_signal_frame_t *)body_raw;
    if (LPR_ISOLATION_ENABLED &&
        !lpr_guest_range_ok((uintptr_t)body, sizeof(*body)))
        lpr_linux_exit_for_signal(11u);
    if (body == 0 || body->magic != LPR_SIGNAL_FRAME_MAGIC ||
        body->native.magic != PACHAOS_PROCESS_SIGNAL_FRAME_MAGIC ||
        body->native.size != PACHAOS_PROCESS_SIGNAL_FRAME_SIZE ||
        body->native.xstate_features != PACHAOS_PROCESS_SIGNAL_XSTATE_FEATURE_MASK)
    {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
        for (;;) {
        }
    }
    lpr_signal_context_from_linux(&body->native, &body->ucontext);
    lpr_linux_signal_mask =
        body->ucontext.uc_sigmask[0] & ~lpr_linux_unblockable_signal_mask();
    if (lpr_linux_sync_native_signal_mask() != 0) {
        lpr_linux_exit_for_signal(11u);
    }
    lpr_native_signal_return(&body->native);
}

_Noreturn void lpr_linux_rt_sigreturn_frame(const struct lpr_linux_user_frame *frame)
{
    if (frame == 0 || frame->rsp == 0) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 128u + 11u);
        for (;;) {
        }
    }
    lpr_linux_rt_sigreturn_body((void *)(uintptr_t)frame->rsp);
}

int64_t lpr_linux_sigaltstack(uint64_t ss_raw, uint64_t old_ss_raw)
{
    uint64_t rsp = 0;
    const struct lpr_linux_user_frame *active_frame =
        lpr_current_linux_user_frame();
    if (active_frame != 0) {
        rsp = active_frame->rsp;
    }
    const int on_altstack = lpr_signal_sp_on_altstack(rsp);
    if (old_ss_raw != 0) {
        lpr_linux_stack_t *old_ss = (lpr_linux_stack_t *)(uintptr_t)old_ss_raw;
        old_ss->ss_sp = lpr_linux_altstack_sp;
        old_ss->ss_size = lpr_linux_altstack_size;
        old_ss->reserved0 = 0;
        old_ss->ss_flags = lpr_linux_altstack_flags;
        if (on_altstack) {
            old_ss->ss_flags |= LPR_LINUX_SS_ONSTACK;
        } else if (lpr_linux_altstack_sp == 0) {
            old_ss->ss_flags |= LPR_LINUX_SS_DISABLE;
        }
    }
    if (ss_raw == 0) {
        return 0;
    }
    if (on_altstack) {
        return -LPR_LINUX_EPERM;
    }
    const lpr_linux_stack_t *ss =
        (const lpr_linux_stack_t *)(uintptr_t)ss_raw;
    if ((ss->ss_flags & ~(LPR_LINUX_SS_DISABLE | LPR_LINUX_SS_AUTODISARM)) != 0) {
        return -LPR_LINUX_EINVAL;
    }
    if ((ss->ss_flags & LPR_LINUX_SS_DISABLE) != 0) {
        lpr_linux_altstack_sp = 0;
        lpr_linux_altstack_size = 0;
        lpr_linux_altstack_flags = LPR_LINUX_SS_DISABLE;
        return 0;
    }
    if (ss->ss_sp == 0 || ss->ss_size < LPR_LINUX_MINSIGSTKSZ ||
        ss->ss_sp > UINT64_MAX - ss->ss_size)
    {
        return -LPR_LINUX_ENOMEM;
    }
    lpr_linux_altstack_sp = ss->ss_sp;
    lpr_linux_altstack_size = ss->ss_size;
    lpr_linux_altstack_flags = ss->ss_flags & LPR_LINUX_SS_AUTODISARM;
    return 0;
}
