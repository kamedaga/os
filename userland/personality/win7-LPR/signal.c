#include "fork-memory.h"
#include <windows.h>
#include <personality/linux_lpr.h>

#include "file-metadata.h"
#include "guest-memory.h"
#include "process.h"
#include "signal.h"
#include "syscall-frame.h"
#include "thread.h"

enum { SIGSEGV = 11, FIRST_REALTIME_SIGNAL = 32, MIN_ALT_STACK = 8192 };
#define SIGNAL_BIT(sig) (UINT64_C(1) << ((sig) - 1))
#define UNBLOCKABLE (SIGNAL_BIT(LPR_LINUX_SIGKILL) | SIGNAL_BIT(LPR_LINUX_SIGSTOP))

struct win7_signal_entry {
    lpr_linux_siginfo_t info;
    uint32_t stop_epoch;
    struct win7_signal_entry *next;
};

struct win7_signal_frame {
    uintptr_t restorer;
    lpr_linux_ucontext_t context;
    lpr_linux_siginfo_t info;
    uint64_t fx_padding;
    unsigned char fx[512];
};
_Static_assert(offsetof(struct win7_signal_frame, fx) % 16 == 8, "guest FP state alignment");

static SRWLOCK signal_lock = SRWLOCK_INIT;
struct win7_process_signals {
    struct win7_signal_state pending;
    lpr_linux_sigaction_record_t actions[LPR_LINUX_SIGNAL_MAX + 1];
};
static struct win7_process_signals initial_signals;
static struct win7_signal_wait *signal_waiters;

static struct win7_process_signals *current_signals(void)
{
    struct win7_process_signals *signals = win7_current_process()->signals;
    return signals ? signals : &initial_signals;
}

#define PROCESS_SIGNALS (current_signals()->pending)
#define SIGNAL_ACTIONS (current_signals()->actions)
static unsigned queued_signals;
static HANDLE signal_heap;
static void (WINAPI *capture_context)(CONTEXT *);
static LONG (NTAPI *continue_context)(CONTEXT *, BOOLEAN);
extern void win7_signal_restorer(void);

bool win7_signals_init(void)
{
    HMODULE native = GetModuleHandleA("ntdll.dll");
    if (!native) return false;
    capture_context = (void (WINAPI *)(CONTEXT *))GetProcAddress(native, "RtlCaptureContext");
    continue_context = (LONG (NTAPI *)(CONTEXT *, BOOLEAN))GetProcAddress(native, "NtContinue");
    signal_heap = GetProcessHeap();
    return capture_context && continue_context && signal_heap;
}

static void drop_signal(struct win7_signal_entry **slot)
{
    struct win7_signal_entry *entry = *slot;
    *slot = entry->next;
    HeapFree(signal_heap, 0, entry);
    __atomic_fetch_sub(&queued_signals, 1, __ATOMIC_RELEASE);
}

void win7_signal_state_init(struct win7_signal_state *state, const struct win7_signal_state *parent)
{
    *state = (struct win7_signal_state){
        .mask = parent ? parent->mask : 0,
        .altstack = {.ss_flags = LPR_LINUX_SS_DISABLE},
    };
}

void win7_signal_state_destroy(struct win7_signal_state *state)
{
    AcquireSRWLockExclusive(&signal_lock);
    while (state->pending) drop_signal(&state->pending);
    ReleaseSRWLockExclusive(&signal_lock);
}

void win7_signals_retire_initial(void)
{
    win7_signal_state_destroy(&initial_signals.pending);
}

struct win7_process_signals *win7_signal_process_clone(void)
{
    struct win7_process_signals *signals = HeapAlloc(signal_heap, HEAP_ZERO_MEMORY, sizeof(*signals));
    if (!signals) return NULL;
    AcquireSRWLockShared(&signal_lock);
    __builtin_memcpy(signals->actions, SIGNAL_ACTIONS, sizeof(signals->actions));
    ReleaseSRWLockShared(&signal_lock);
    return signals;
}

void win7_signal_process_destroy(struct win7_process_signals *signals)
{
    if (!signals) return;
    win7_signal_state_destroy(&signals->pending);
    HeapFree(signal_heap, 0, signals);
}

void win7_signals_export_exec(struct win7_exec_image *image)
{
    struct win7_signal_state *state = win7_current_signals();
    image->signal_mask = state->mask;
    image->ignored_signals = 0;
    image->thread_pending = 0;
    image->process_pending = 0;
    AcquireSRWLockShared(&signal_lock);
    for (unsigned sig = 1; sig <= LPR_LINUX_SIGNAL_MAX; ++sig)
        if (SIGNAL_ACTIONS[sig].handler == LPR_LINUX_SIG_IGN) image->ignored_signals |= SIGNAL_BIT(sig);
    for (const struct win7_signal_entry *entry = state->pending; entry; entry = entry->next)
        image->pending[image->thread_pending++] = entry->info;
    for (const struct win7_signal_entry *entry = PROCESS_SIGNALS.pending; entry; entry = entry->next)
        image->pending[image->thread_pending + image->process_pending++] = entry->info;
    ReleaseSRWLockShared(&signal_lock);
}

int win7_signals_import_exec(const struct win7_exec_image *image)
{
    struct win7_signal_state *state = win7_current_signals();
    if (image->thread_pending > WIN7_MAX_PENDING_SIGNALS ||
        image->process_pending > WIN7_MAX_PENDING_SIGNALS - image->thread_pending) return -22;
    state->mask = image->signal_mask & ~UNBLOCKABLE;
    for (unsigned sig = 1; sig <= LPR_LINUX_SIGNAL_MAX; ++sig)
        if (image->ignored_signals & SIGNAL_BIT(sig)) SIGNAL_ACTIONS[sig].handler = LPR_LINUX_SIG_IGN;
    for (unsigned i = 0; i < image->thread_pending + image->process_pending; ++i) {
        const lpr_linux_siginfo_t *info = &image->pending[i];
        if (info->si_signo <= 0 || info->si_signo > LPR_LINUX_SIGNAL_MAX) return -22;
        int result = win7_signal_enqueue(i < image->thread_pending ? state : &PROCESS_SIGNALS, info);
        if (result) return result;
    }
    return 0;
}

static bool default_ignored(unsigned sig)
{
    return sig == LPR_LINUX_SIGCHLD || sig == LPR_LINUX_SIGURG ||
           sig == LPR_LINUX_SIGWINCH || sig == LPR_LINUX_SIGCONT;
}

static bool ignored(unsigned sig, uint64_t handler)
{
    return handler == LPR_LINUX_SIG_IGN || (handler == LPR_LINUX_SIG_DFL && default_ignored(sig));
}

bool win7_signal_wait_begin(struct win7_signal_wait *wait)
{
    *wait = (struct win7_signal_wait) {
        .event = CreateEventW(NULL, FALSE, FALSE, NULL),
        .thread = win7_current_signals(),
        .process = current_signals(),
    };
    if (!wait->event) return false;
    AcquireSRWLockExclusive(&signal_lock);
    wait->next = signal_waiters;
    signal_waiters = wait;
    ReleaseSRWLockExclusive(&signal_lock);
    return true;
}

static bool has_deliverable(const struct win7_signal_entry *entry, uint64_t blocked,
                            const lpr_linux_sigaction_record_t *actions)
{
    for (; entry; entry = entry->next) {
        unsigned sig = entry->info.si_signo;
        if (!(blocked & SIGNAL_BIT(sig)) && !ignored(sig, actions[sig].handler)) return true;
    }
    return false;
}

bool win7_signal_wait_pending(struct win7_signal_wait *wait)
{
    AcquireSRWLockShared(&signal_lock);
    uint64_t mask = wait->thread->mask;
    bool pending = has_deliverable(wait->thread->pending, mask, wait->process->actions) ||
                   has_deliverable(wait->process->pending.pending, mask, wait->process->actions);
    ReleaseSRWLockShared(&signal_lock);
    return pending;
}

bool win7_thread_has_pending_signal(struct win7_signal_state *thread,
                                    const struct win7_guest_process *guest)
{
    if (!__atomic_load_n(&queued_signals, __ATOMIC_ACQUIRE)) return false;
    struct win7_signal_wait current = {
        .thread = thread, .process = guest->signals ? guest->signals : &initial_signals,
    };
    return win7_signal_wait_pending(&current);
}

bool win7_signal_pending(void)
{
    return win7_thread_has_pending_signal(win7_current_signals(), win7_current_process());
}

void win7_signal_wait_end(struct win7_signal_wait *wait)
{
    AcquireSRWLockExclusive(&signal_lock);
    struct win7_signal_wait **slot = &signal_waiters;
    while (*slot != wait) slot = &(*slot)->next;
    *slot = wait->next;
    ReleaseSRWLockExclusive(&signal_lock);
    CloseHandle(wait->event);
}

void win7_signal_wake_waiters(void)
{
    const struct win7_process_signals *process = current_signals();
    AcquireSRWLockShared(&signal_lock);
    for (const struct win7_signal_wait *wait = signal_waiters; wait; wait = wait->next)
        if (wait->process == process) SetEvent(wait->event);
    ReleaseSRWLockShared(&signal_lock);
}

bool win7_signal_is_stop(unsigned sig)
{
    return sig == LPR_LINUX_SIGSTOP || sig == LPR_LINUX_SIGTSTP ||
           sig == LPR_LINUX_SIGTTIN || sig == LPR_LINUX_SIGTTOU;
}

int win7_signal_enqueue(struct win7_signal_state *state, const lpr_linux_siginfo_t *info)
{
    unsigned sig = info->si_signo;
    AcquireSRWLockExclusive(&signal_lock);
    if (sig == LPR_LINUX_SIGCHLD && (info->si_code == 5 || info->si_code == 6) &&
        (SIGNAL_ACTIONS[sig].flags & 1)) { /* SA_NOCLDSTOP */
        ReleaseSRWLockExclusive(&signal_lock);
        return 0;
    }
    if (sig == LPR_LINUX_SIGCONT) {
        struct win7_signal_entry **slot = &PROCESS_SIGNALS.pending;
        while (*slot) {
            if (win7_signal_is_stop((*slot)->info.si_signo)) drop_signal(slot);
            else slot = &(*slot)->next;
        }
    }
    if (SIGNAL_ACTIONS[sig].handler == LPR_LINUX_SIG_IGN ||
        (ignored(sig, SIGNAL_ACTIONS[sig].handler) && !(state->mask & SIGNAL_BIT(sig)) &&
         state != &PROCESS_SIGNALS)) {
        ReleaseSRWLockExclusive(&signal_lock);
        return 0;
    }
    struct win7_signal_entry **tail = &state->pending;
    while (*tail) {
        if (sig < FIRST_REALTIME_SIGNAL && (*tail)->info.si_signo == (int)sig) {
            ReleaseSRWLockExclusive(&signal_lock);
            return 0;
        }
        tail = &(*tail)->next;
    }
    struct win7_signal_entry *entry = NULL;
    if (__atomic_load_n(&queued_signals, __ATOMIC_RELAXED) < WIN7_MAX_PENDING_SIGNALS)
        entry = HeapAlloc(signal_heap, 0, sizeof(*entry));
    if (entry) {
        *entry = (struct win7_signal_entry){
            .info = *info, .stop_epoch = win7_signal_is_stop(sig) ? win7_process_continue_epoch() : 0,
        };
        *tail = entry;
        __atomic_fetch_add(&queued_signals, 1, __ATOMIC_RELEASE);
        for (const struct win7_signal_wait *wait = signal_waiters; wait; wait = wait->next) {
            if (state != wait->thread && state != &wait->process->pending) continue;
            if (!(wait->thread->mask & SIGNAL_BIT(sig)) &&
                !ignored(sig, wait->process->actions[sig].handler)) SetEvent(wait->event);
        }
    }
    ReleaseSRWLockExclusive(&signal_lock);
    return entry ? 0 : -11;
}

int win7_signal_process_event(const lpr_linux_siginfo_t *info)
{
    return win7_signal_enqueue(&PROCESS_SIGNALS, info);
}

bool win7_signal_keeps_children(void)
{
    AcquireSRWLockShared(&signal_lock);
    lpr_linux_sigaction_record_t action = SIGNAL_ACTIONS[LPR_LINUX_SIGCHLD];
    ReleaseSRWLockShared(&signal_lock);
    return action.handler != LPR_LINUX_SIG_IGN && !(action.flags & 2); /* SA_NOCLDWAIT */
}

bool win7_signal_blocked_or_ignored(unsigned signal)
{
    AcquireSRWLockShared(&signal_lock);
    bool blocked = (win7_current_signals()->mask & SIGNAL_BIT(signal)) ||
                   SIGNAL_ACTIONS[signal].handler == LPR_LINUX_SIG_IGN;
    ReleaseSRWLockShared(&signal_lock);
    return blocked;
}

int64_t win7_rt_sigaction(uint64_t sig, const lpr_linux_sigaction_record_t *action,
                          lpr_linux_sigaction_record_t *old, uint64_t sigsetsize)
{
    if (!sig || sig > LPR_LINUX_SIGNAL_MAX || sigsetsize != 8 ||
        (action && (sig == LPR_LINUX_SIGKILL || sig == LPR_LINUX_SIGSTOP))) return -22;
    if ((action && !win7_guest_memory(action, sizeof(*action), false)) ||
        (old && !win7_guest_memory(old, sizeof(*old), true))) return -14;
    lpr_linux_sigaction_record_t next;
    if (action) next = *action;
    AcquireSRWLockExclusive(&signal_lock);
    if (old) *old = SIGNAL_ACTIONS[sig];
    if (action) SIGNAL_ACTIONS[sig] = next;
    ReleaseSRWLockExclusive(&signal_lock);
    return 0;
}

int64_t win7_rt_sigprocmask(uint64_t how, const uint64_t *set, uint64_t *old, uint64_t sigsetsize)
{
    if (sigsetsize != 8 || (set && how > LPR_LINUX_SIG_SETMASK)) return -22;
    if ((set && !win7_guest_memory(set, sizeof(*set), false)) ||
        (old && !win7_guest_memory(old, sizeof(*old), true))) return -14;
    uint64_t next = set ? *set & ~UNBLOCKABLE : 0;
    struct win7_signal_state *state = win7_current_signals();
    AcquireSRWLockExclusive(&signal_lock);
    if (old) *old = state->mask;
    if (set) {
        if (how == LPR_LINUX_SIG_BLOCK) state->mask |= next;
        else if (how == LPR_LINUX_SIG_UNBLOCK) state->mask &= ~next;
        else state->mask = next;
    }
    ReleaseSRWLockExclusive(&signal_lock);
    return 0;
}

int64_t win7_rt_sigpending(uint64_t *out, uint64_t sigsetsize)
{
    if (sigsetsize > 8) return -22;
    if (!win7_guest_memory(out, sigsetsize, true)) return -14;
    struct win7_signal_state *state = win7_current_signals();
    uint64_t pending = 0;
    AcquireSRWLockShared(&signal_lock);
    for (const struct win7_signal_entry *e = state->pending; e; e = e->next)
        if (SIGNAL_ACTIONS[e->info.si_signo].handler != LPR_LINUX_SIG_IGN) pending |= SIGNAL_BIT(e->info.si_signo);
    for (const struct win7_signal_entry *e = PROCESS_SIGNALS.pending; e; e = e->next)
        if (SIGNAL_ACTIONS[e->info.si_signo].handler != LPR_LINUX_SIG_IGN) pending |= SIGNAL_BIT(e->info.si_signo);
    pending &= state->mask;
    ReleaseSRWLockShared(&signal_lock);
    __builtin_memcpy(out, &pending, sigsetsize);
    return 0;
}

static bool on_altstack(const lpr_linux_stack_t *stack, uintptr_t sp)
{
    return !(stack->ss_flags & LPR_LINUX_SS_DISABLE) && sp >= stack->ss_sp &&
           sp - stack->ss_sp < stack->ss_size;
}

int64_t win7_sigaltstack(const lpr_linux_stack_t *set, lpr_linux_stack_t *old, uintptr_t frame)
{
    if ((set && !win7_guest_memory(set, sizeof(*set), false)) ||
        (old && !win7_guest_memory(old, sizeof(*old), true))) return -14;
    struct win7_signal_state *state = win7_current_signals();
    bool on_stack = on_altstack(&state->altstack, win7_guest_rsp((const void *)frame));
    lpr_linux_stack_t next;
    if (set) {
        next = *set;
        if (on_stack) return -1;
        if (next.ss_flags == LPR_LINUX_SS_DISABLE) next = (lpr_linux_stack_t){.ss_flags = LPR_LINUX_SS_DISABLE};
        else {
            if (next.ss_flags & ~LPR_LINUX_SS_AUTODISARM) return -22;
            if (next.ss_size < MIN_ALT_STACK) return -12;
        }
    }
    if (old) {
        *old = state->altstack;
        if (on_stack) old->ss_flags |= LPR_LINUX_SS_ONSTACK;
    }
    if (set) state->altstack = next;
    return 0;
}

int64_t win7_kill(int32_t pid, int32_t tid, uint64_t sig, bool thread_directed)
{
    if (sig > LPR_LINUX_SIGNAL_MAX || (thread_directed && tid <= 0)) return -22;
    DWORD self = win7_process_pid();
    lpr_linux_siginfo_t info = {.si_signo = sig, .si_code = thread_directed ? -6 : 0};
    info.payload[0] = ((uint64_t)WIN7_GUEST_UID << 32) | self;
    if (thread_directed) {
        if (pid && pid != (int32_t)self) return -38;
        return win7_thread_signal(tid, &info);
    }
    if (pid != (int32_t)self || sig == LPR_LINUX_SIGCONT || sig == LPR_LINUX_SIGKILL) {
        return pid <= 0 ? win7_process_signal_group(pid, &info) :
                          win7_process_send_signal((uint32_t)pid, &info);
    }
    return sig ? win7_signal_enqueue(&PROCESS_SIGNALS, &info) : 0;
}

uintptr_t win7_signal_stack(void)
{
    return __atomic_load_n(&queued_signals, __ATOMIC_ACQUIRE) ? win7_native_stack() : 0;
}

static struct win7_signal_entry **next_signal(struct win7_signal_entry **slot, uint64_t mask,
                                               struct win7_signal_entry **best)
{
    for (; *slot; slot = &(*slot)->next) {
        unsigned sig = (*slot)->info.si_signo;
        if (mask & SIGNAL_BIT(sig)) continue;
        if (!best || sig < (unsigned)(*best)->info.si_signo) best = slot;
    }
    return best;
}

static void save_context(struct win7_signal_frame *signal_frame, const struct win7_syscall_frame *syscall)
{
    const struct win7_syscall_registers *r = syscall->regs;
    uint64_t *g = signal_frame->context.uc_mcontext.gregs;
    g[LPR_GREG_R8] = r->r8;
    g[LPR_GREG_R9] = r->r9;
    g[LPR_GREG_R10] = r->r10;
    g[LPR_GREG_R11] = r->rflags;
    g[LPR_GREG_R12] = r->r12;
    g[LPR_GREG_R13] = r->r13;
    g[LPR_GREG_R14] = r->r14;
    g[LPR_GREG_R15] = r->r15;
    g[LPR_GREG_RDI] = r->rdi;
    g[LPR_GREG_RSI] = r->rsi;
    g[LPR_GREG_RBP] = r->rbp;
    g[LPR_GREG_RBX] = r->rbx;
    g[LPR_GREG_RDX] = r->rdx;
    g[LPR_GREG_RAX] = syscall->result;
    g[LPR_GREG_RCX] = r->rip;
    g[LPR_GREG_RSP] = win7_guest_rsp(syscall);
    g[LPR_GREG_RIP] = r->rip;
    g[LPR_GREG_EFL] = r->rflags;
    __builtin_memcpy(signal_frame->fx, syscall->fx, sizeof(signal_frame->fx));
    signal_frame->context.uc_mcontext.fpregs = (uintptr_t)signal_frame->fx;
}

static void save_native_context(struct win7_signal_frame *frame, const CONTEXT *native)
{
    uint64_t *g = frame->context.uc_mcontext.gregs;
    g[LPR_GREG_R8] = native->R8;
    g[LPR_GREG_R9] = native->R9;
    g[LPR_GREG_R10] = native->R10;
    g[LPR_GREG_R11] = native->R11;
    g[LPR_GREG_R12] = native->R12;
    g[LPR_GREG_R13] = native->R13;
    g[LPR_GREG_R14] = native->R14;
    g[LPR_GREG_R15] = native->R15;
    g[LPR_GREG_RDI] = native->Rdi;
    g[LPR_GREG_RSI] = native->Rsi;
    g[LPR_GREG_RBP] = native->Rbp;
    g[LPR_GREG_RBX] = native->Rbx;
    g[LPR_GREG_RDX] = native->Rdx;
    g[LPR_GREG_RAX] = native->Rax;
    g[LPR_GREG_RCX] = native->Rcx;
    g[LPR_GREG_RSP] = native->Rsp;
    g[LPR_GREG_RIP] = native->Rip;
    g[LPR_GREG_EFL] = native->EFlags;
    __builtin_memcpy(frame->fx, &native->FltSave, sizeof(frame->fx));
}

static _Noreturn void restore_context(const lpr_linux_mcontext_t *guest, const unsigned char *fx)
{
    CONTEXT context;
    capture_context(&context);
    context.ContextFlags = CONTEXT_FULL | CONTEXT_SEGMENTS;
    const uint64_t *g = guest->gregs;
    context.R8 = g[LPR_GREG_R8];
    context.R9 = g[LPR_GREG_R9];
    context.R10 = g[LPR_GREG_R10];
    context.R11 = g[LPR_GREG_R11];
    context.R12 = g[LPR_GREG_R12];
    context.R13 = g[LPR_GREG_R13];
    context.R14 = g[LPR_GREG_R14];
    context.R15 = g[LPR_GREG_R15];
    context.Rdi = g[LPR_GREG_RDI];
    context.Rsi = g[LPR_GREG_RSI];
    context.Rbp = g[LPR_GREG_RBP];
    context.Rbx = g[LPR_GREG_RBX];
    context.Rdx = g[LPR_GREG_RDX];
    context.Rax = g[LPR_GREG_RAX];
    context.Rcx = g[LPR_GREG_RCX];
    context.Rsp = g[LPR_GREG_RSP];
    context.Rip = g[LPR_GREG_RIP];
    context.EFlags = (context.EFlags & ~0x250dd5u) | ((DWORD)g[LPR_GREG_EFL] & 0x250dd5u);
    if (fx) {
        __builtin_memcpy(&context.FltSave, fx, sizeof(context.FltSave));
        context.MxCsr = context.FltSave.MxCsr;
    }
    continue_context(&context, FALSE);
    win7_process_exit(0, SIGSEGV);
}

static void deliver_signal(uintptr_t frame, uint64_t restart_nr, bool retry_if_empty,
                           const uint64_t *saved_mask, const CONTEXT *native)
{
    struct win7_syscall_frame *syscall = (void *)frame;
    struct win7_signal_state *state = win7_current_signals();
    lpr_linux_siginfo_t info;
    lpr_linux_sigaction_record_t action;
    uint64_t old_mask;
    uint32_t stop_epoch;
again:
    AcquireSRWLockExclusive(&signal_lock);
    for (;;) {
        struct win7_signal_entry **entry = next_signal(&state->pending, state->mask, NULL);
        if (!entry) entry = next_signal(&PROCESS_SIGNALS.pending, state->mask, NULL);
        if (!entry) {
            ReleaseSRWLockExclusive(&signal_lock);
            if (retry_if_empty && restart_nr != UINT64_MAX) {
                syscall->result = restart_nr;
                syscall->regs->rip -= 2;
            }
            return;
        }
        info = (*entry)->info;
        stop_epoch = (*entry)->stop_epoch;
        drop_signal(entry);
        action = SIGNAL_ACTIONS[info.si_signo];
        if (!ignored(info.si_signo, action.handler)) break;
    }
    if (action.handler == LPR_LINUX_SIG_DFL) {
        ReleaseSRWLockExclusive(&signal_lock);
        if (win7_signal_is_stop(info.si_signo)) {
            win7_process_stop(info.si_signo, stop_epoch);
            win7_process_collect_remote_signals();
            goto again;
        }
        win7_process_exit(0, info.si_signo);
    }
    old_mask = saved_mask ? *saved_mask : state->mask;
    state->mask |= action.mask;
    if (!(action.flags & LPR_LINUX_SA_NODEFER)) state->mask |= SIGNAL_BIT(info.si_signo);
    state->mask &= ~UNBLOCKABLE;
    if (action.flags & LPR_LINUX_SA_RESETHAND) SIGNAL_ACTIONS[info.si_signo].handler = LPR_LINUX_SIG_DFL;
    ReleaseSRWLockExclusive(&signal_lock);

    uintptr_t top = native ? native->Rsp : win7_guest_rsp(syscall);
    lpr_linux_stack_t alt = state->altstack;
    bool use_alt = (action.flags & LPR_LINUX_SA_ONSTACK) &&
                   !(alt.ss_flags & LPR_LINUX_SS_DISABLE) && !on_altstack(&alt, top);
    /* Capture before writing the Linux frame, which can overlap the retired
       syscall save area. The signal code itself is on the native stack. */
    _Alignas(16) struct win7_signal_frame context = {.info = info};
    if (native) save_native_context(&context, native);
    else save_context(&context, syscall);
    if (restart_nr == LPR_LINUX_SYS_RESTART_SYSCALL) win7_cancel_restart();
    else if (restart_nr != UINT64_MAX && (action.flags & LPR_LINUX_SA_RESTART)) {
        uint64_t *g = context.context.uc_mcontext.gregs;
        g[LPR_GREG_RAX] = restart_nr;
        g[LPR_GREG_RIP] -= 2;
    }
    if (use_alt) {
        if (alt.ss_size > UINTPTR_MAX - alt.ss_sp) win7_process_exit(0, SIGSEGV);
        top = alt.ss_sp + alt.ss_size;
        if (alt.ss_flags & LPR_LINUX_SS_AUTODISARM)
            state->altstack = (lpr_linux_stack_t){.ss_flags = LPR_LINUX_SS_DISABLE};
    } else {
        if (top < 128) win7_process_exit(0, SIGSEGV);
        top -= 128;
    }
    if (top < sizeof(context) + 24) win7_process_exit(0, SIGSEGV);
    uintptr_t destination = ((top - sizeof(context) - 8) & ~(uintptr_t)15) + 8;
    if ((use_alt && destination < alt.ss_sp) ||
        !win7_guest_memory((void *)destination, sizeof(context), true)) win7_process_exit(0, SIGSEGV);

    struct win7_signal_frame *guest = (void *)destination;
    context.restorer = (uintptr_t)win7_signal_restorer;
    context.context.uc_stack = alt;
    context.context.uc_sigmask[0] = old_mask;
    context.context.uc_mcontext.fpregs = (uintptr_t)guest->fx;
    __builtin_memcpy(guest, &context, sizeof(context));
    uint64_t *g = context.context.uc_mcontext.gregs;
    g[LPR_GREG_RDI] = info.si_signo;
    g[LPR_GREG_RSI] = (uintptr_t)&guest->info;
    g[LPR_GREG_RDX] = (uintptr_t)&guest->context;
    g[LPR_GREG_RSP] = destination;
    g[LPR_GREG_RIP] = action.handler;
    g[LPR_GREG_RAX] = 0;
    g[LPR_GREG_EFL] &= ~UINT64_C(0x10500);
    restore_context(&context.context.uc_mcontext, context.fx);
}

void win7_deliver_signal(uintptr_t frame)
{
    const struct win7_syscall_frame *syscall = (const void *)frame;
    deliver_signal(frame, syscall->restart_nr, true, NULL, NULL);
}

void win7_deliver_wait_signal(uintptr_t frame)
{
    deliver_signal(frame, LPR_LINUX_SYS_WAIT4, false, NULL, NULL);
}

_Noreturn void win7_deliver_interrupt(CONTEXT *native)
{
    win7_process_checkpoint();
    win7_process_collect_remote_signals();
    deliver_signal(0, UINT64_MAX, false, NULL, native);
    continue_context(native, FALSE);
    win7_process_exit(0, SIGSEGV);
}

uint64_t win7_replace_signal_mask(uint64_t mask)
{
    struct win7_signal_state *state = win7_current_signals();
    AcquireSRWLockExclusive(&signal_lock);
    uint64_t previous = state->mask;
    state->mask = mask & ~UNBLOCKABLE;
    ReleaseSRWLockExclusive(&signal_lock);
    return previous;
}

void win7_deliver_temporary_mask_signal(uintptr_t frame, const uint64_t *saved_mask)
{
    deliver_signal(frame, UINT64_MAX, false, saved_mask, NULL);
}

int64_t win7_rt_sigsuspend(const uint64_t *mask, uint64_t size, uintptr_t frame)
{
    if (size != sizeof(*mask)) return -22;
    if (!win7_guest_memory(mask, sizeof(*mask), false)) return -14;
    uint64_t saved_mask = win7_replace_signal_mask(*mask);
    int result = -12;
    for (;;) {
        struct win7_signal_wait wait;
        if (!win7_signal_wait_begin(&wait)) break;
        result = win7_process_wait_signal(&wait);
        win7_signal_wait_end(&wait);
        if (result) break;
        struct win7_syscall_frame *syscall = (void *)frame;
        syscall->result = (uint64_t)-4;
        /* A caught signal resumes after sigsuspend through its signal frame.
           If another thread took the signal first, continue waiting. */
        win7_deliver_temporary_mask_signal(frame, &saved_mask);
        result = -12;
    }
    win7_replace_signal_mask(saved_mask);
    return result;
}

_Noreturn void win7_rt_sigreturn(uintptr_t frame)
{
    uintptr_t rsp = win7_guest_rsp((const void *)frame);
    if (rsp < 8) win7_process_exit(0, SIGSEGV);
    const struct win7_signal_frame *signal_frame = (const void *)(rsp - 8);
    if (!win7_guest_memory(signal_frame, sizeof(*signal_frame), false) ||
        signal_frame->restorer != (uintptr_t)win7_signal_restorer) win7_process_exit(0, SIGSEGV);
    lpr_linux_ucontext_t context = signal_frame->context;
    const unsigned char *fx = (const void *)(uintptr_t)context.uc_mcontext.fpregs;
    if (fx && !win7_guest_memory(fx, 512, false)) win7_process_exit(0, SIGSEGV);
    struct win7_signal_state *state = win7_current_signals();
    AcquireSRWLockExclusive(&signal_lock);
    state->mask = context.uc_sigmask[0] & ~UNBLOCKABLE;
    ReleaseSRWLockExclusive(&signal_lock);
    state->altstack = context.uc_stack;
    win7_cancel_restart();
    restore_context(&context.uc_mcontext, fx);
}

bool win7_signal_fork_save(struct win7_fork_memory *memory)
{
    struct win7_signal_state *state = win7_current_signals();
    AcquireSRWLockShared(&signal_lock);
    bool saved = win7_fork_memory_write(memory, SIGNAL_ACTIONS, sizeof(SIGNAL_ACTIONS)) &&
                 win7_fork_memory_write(memory, &state->mask, sizeof(state->mask)) &&
                 win7_fork_memory_write(memory, &state->altstack, sizeof(state->altstack));
    ReleaseSRWLockShared(&signal_lock);
    return saved;
}

bool win7_signal_fork_load(struct win7_fork_memory *memory)
{
    struct win7_signal_state *state = win7_current_signals();
    return win7_fork_memory_read(memory, SIGNAL_ACTIONS, sizeof(SIGNAL_ACTIONS)) &&
           win7_fork_memory_read(memory, &state->mask, sizeof(state->mask)) &&
           win7_fork_memory_read(memory, &state->altstack, sizeof(state->altstack));
}
