#define _GNU_SOURCE
#include "seccomp.h"
#include "../runtime/lpr_seccomp_bpf.h"
#include "descriptors.h"
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

struct action { uintptr_t handler, flags, restorer, mask; };
struct frame {
    ucontext_t context;
    siginfo_t info;
};
static struct action actions[65];
static _Thread_local stack_t alternate = {.ss_flags = SS_DISABLE};
static _Thread_local uint64_t mask, suspend_mask;
static _Thread_local int suspended;
static _Thread_local long restart = -1;

static int on_stack(uintptr_t sp)
{
    return !(alternate.ss_flags & SS_DISABLE) &&
           sp - (uintptr_t)alternate.ss_sp < alternate.ss_size;
}

static int set_mask(uint64_t next)
{
    next &= ~((1ull << (SIGKILL - 1)) | (1ull << (SIGSTOP - 1)));
    int rc = thread_id() != process_id() ? 0 : job_call(LPRS_MASK, (uint32_t)next, next >> 32);
    if (!rc) mask = next;
    return rc;
}

static int set_action(int sig, struct action next)
{
    int rc = job_call(LPRS_ACTION, sig, next.handler > 1 ? 2 : next.handler);
    if (!rc && sig == SIGCHLD) rc = job_call(LPRS_SET_ACTION_FLAGS, next.flags, 0);
    if (!rc) actions[sig] = next;
    return rc;
}

void restore_signals(const struct lprs_start *start)
{
    mask = start->signal_mask;

    for (int sig = 1; sig <= 64; ++sig) {
        if (start->ignored_signals & (UINT64_C(1) << (sig - 1))) {
            actions[sig].handler = 1;
        }
    }
}

void signal_exec(void)
{
    for (int i = 1; i <= 64; ++i)
        if (actions[i].handler != 1) actions[i] = (struct action){0};
    suspended = 0;
    alternate = (stack_t){.ss_flags = SS_DISABLE};
    job_call(LPRS_EXEC, 0, 0);
}

/* 部分転送は完了済み。再実行できるのは未転送で割り込まれた操作だけ。 */
void signal_result(long number, long result)
{
    restart = -1;
    if (result != -EINTR) return;
    switch (number) {
    case SYS_accept: case SYS_accept4: case SYS_connect: case SYS_sendmsg: case SYS_recvmsg:
    case SYS_sendmmsg: case SYS_recvmmsg:
    case SYS_sendto: case SYS_recvfrom:
    case SYS_read: case SYS_write: case SYS_readv: case SYS_writev:
    case SYS_wait4: case SYS_waitid: case SYS_open: case SYS_openat:
        restart = number;
    }
}

/* ユーザーのスタックに配送ごとの復帰点を積む。ネスト中のハンドラが
 * 外側のレジスタやマスクを上書きしない。TLSの基底は復帰時の値を使う。 */
static void save_context(greg_t *g, const registers *r)
{
    g[REG_R8] = r->r8; g[REG_R9] = r->r9; g[REG_R10] = r->r10; g[REG_R11] = r->r11;
    g[REG_R12] = r->r12; g[REG_R13] = r->r13; g[REG_R14] = r->r14; g[REG_R15] = r->r15;
    g[REG_RDI] = r->rdi; g[REG_RSI] = r->rsi; g[REG_RBP] = r->rbp; g[REG_RBX] = r->rbx;
    g[REG_RDX] = r->rdx; g[REG_RAX] = r->rax; g[REG_RCX] = r->rcx;
    g[REG_RSP] = r->rsp; g[REG_RIP] = r->rip; g[REG_EFL] = r->rflags;
}

static long restore(registers *r)
{
    const struct frame *frame = (void *)r->rsp;
    if (linux_pku && !guest_accessible(frame, sizeof *frame, PACHA_VM_READ))
        _Exit(128 + SIGSEGV);
    const greg_t *g = frame->context.uc_mcontext.gregs;
    uint64_t saved;
    memcpy(&saved, &frame->context.uc_sigmask, sizeof saved);
    set_mask(saved);
    r->r8 = g[REG_R8]; r->r9 = g[REG_R9]; r->r10 = g[REG_R10]; r->r11 = g[REG_R11];
    r->r12 = g[REG_R12]; r->r13 = g[REG_R13]; r->r14 = g[REG_R14]; r->r15 = g[REG_R15];
    r->rdi = g[REG_RDI]; r->rsi = g[REG_RSI]; r->rbp = g[REG_RBP]; r->rbx = g[REG_RBX];
    r->rdx = g[REG_RDX]; r->rax = g[REG_RAX]; r->rcx = g[REG_RCX];
    r->rsp = g[REG_RSP]; r->rip = g[REG_RIP]; r->rflags = g[REG_EFL];
    return r->rax;
}

static void deliver(registers *r, unsigned sig, const siginfo_t *info)
{
    struct action a = actions[sig];
    if (a.handler == 1 || (!a.handler && sig == SIGCHLD)) return;
    if (!a.handler) _Exit(128 + sig);
    uintptr_t top = r->rsp - 128;
    if ((a.flags & SA_ONSTACK) && !(alternate.ss_flags & SS_DISABLE) && !on_stack(r->rsp))
        top = (uintptr_t)alternate.ss_sp + alternate.ss_size;
    uintptr_t base = (top - sizeof(struct frame)) & ~15ull;
    if (on_stack(top - 1) && !on_stack(base - 8)) _Exit(128 + SIGSEGV);
    struct frame *frame = (void *)base;
    if (linux_pku && !guest_accessible((void *)(base - 8), sizeof *frame + 8, PACHA_VM_WRITE))
        _Exit(128 + SIGSEGV);
    memset(frame, 0, sizeof *frame);
    frame->context.uc_stack = alternate;
    frame->info = *info;
    uint64_t old = suspended ? suspend_mask : mask;
    suspended = 0;
    memcpy(&frame->context.uc_sigmask, &old, sizeof old);
    if (restart >= 0 && (a.flags & SA_RESTART)) {
        r->rax = restart;
        r->rip -= 2;
    }
    restart = -1;
    save_context(frame->context.uc_mcontext.gregs, r);
    if (a.flags & SA_RESETHAND) set_action(sig, (struct action){0});
    uint64_t blocked = mask | a.mask;
    if (!(a.flags & SA_NODEFER)) blocked |= 1ull << (sig - 1);
    set_mask(blocked);
    r->rsp = base - 8;
    *(uintptr_t *)r->rsp = a.restorer;
    r->rip = a.handler;
    r->rdi = sig;
    r->rsi = (uintptr_t)&frame->info;
    r->rdx = (uintptr_t)&frame->context;
}

void receive_signal(registers *r, unsigned sig, int sender)
{
    job_call(LPRS_CHECK, sig, 0);
    siginfo_t info = {.si_signo = sig};
    info.si_pid = sender;
    info.si_uid = current_credentials()->user.real;
    deliver(r, sig, &info);
}

void seccomp_trap(registers *r, unsigned data)
{
    if ((mask & (1ull << (SIGSYS - 1))) || actions[SIGSYS].handler <= 1)
        _Exit(-SIGSYS);
    siginfo_t info = {.si_signo = SIGSYS, .si_errno = data, .si_code = 1};
    info.si_call_addr = (void *)r->rip;
    info.si_syscall = r->rax;
    info.si_arch = LPR_SECCOMP_AUDIT_ARCH_X86_64;
    restart = -1;
    deliver(r, SIGSYS, &info);
}

static int altstack(uintptr_t sp, const stack_t *in, stack_t *out)
{
    stack_t old = alternate;
    if (on_stack(sp)) old.ss_flags |= SS_ONSTACK;
    if (in) {
        if (on_stack(sp)) return -EPERM;
        if (in->ss_flags == SS_DISABLE) alternate = (stack_t){.ss_flags = SS_DISABLE};
        else {
            if (in->ss_flags) return -EINVAL;
            if (in->ss_size < MINSIGSTKSZ) return -ENOMEM;
            alternate = *in;
        }
    }
    if (out) *out = old;
    return 0;
}

/* タイムアウトとシグナルを同じ端点で待つ。ブロック中のシグナルが
 * 到着しても元の絶対期限は変えない。 */
static long sleep_for(int clock, int flags, const struct timespec *request, struct timespec *left)
{
    if (clock == CLOCK_BOOTTIME) clock = CLOCK_MONOTONIC;
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) return -EINVAL;
    if (flags & ~TIMER_ABSTIME) return -EINVAL;
    if (!request) return -EFAULT;
    uint64_t interval;
    if (to_ns(*request, &interval)) return -EINVAL;
    if (flags) {
        struct pacha_time now;
        int source = clock == CLOCK_REALTIME ? PACHA_REALTIME : PACHA_MONOTONIC;
        if (pacha_sys_time_read((struct pacha_value){source}, &now)) return -EIO;
        if (interval <= now.ns) return 0;
        interval -= now.ns;
    }
    uint64_t now = monotonic_ns();
    if (interval > UINT64_MAX - now) return -EINVAL;
    uint64_t end = now + interval;
    while (now < end) {
        if (job_interrupted()) {
            uint64_t ns = end - now;
            if (left && !flags) *left = (struct timespec){ns / 1000000000, ns % 1000000000};
            return -EINTR;
        }
        int rc = job_wait(SIGNAL_CHANGED, end);
        if (rc == -ETIMEDOUT) return 0;
        if (rc) return rc;
        now = monotonic_ns();
    }
    return 0;
}

static long timed_wait(uint64_t mask, siginfo_t *info, const struct timespec *timeout)
{
    uint64_t end = PACHA_FOREVER;
    if (timeout) {
        uint64_t interval, now = monotonic_ns();
        if (to_ns(*timeout, &interval)) return -EINVAL;
        if (interval < UINT64_MAX - now) end = now + interval;
    }
    for (;;) {
        job_clear();
        int sender;
        int sig = consume_signal(mask, &sender);
        if (sig < 0) return sig;
        if (sig) {
            if (info) {
                memset(info, 0, sizeof *info);
                info->si_signo = sig;
                info->si_pid = sender;
                info->si_uid = current_credentials()->user.real;
            }
            return sig;
        }
        if (job_interrupted()) return -EINTR;
        int rc = job_wait(SIGNAL_CHANGED, end);
        if (rc) return rc == -ETIMEDOUT ? -EAGAIN : rc;
    }
}

long signal_call(registers *r)
{
    long a = r->rdi, b = r->rsi, c = r->rdx;
    switch (r->rax) {
    case SYS_nanosleep: return sleep_for(CLOCK_MONOTONIC, 0, (void *)a, (void *)b);
    case SYS_clock_nanosleep: return sleep_for(a, b, (void *)c, (void *)r->r10);
    case SYS_sigaltstack: return altstack(r->rsp, (void *)a, (void *)b);
    case SYS_rt_sigaction: {
        if (a < 1 || a > 64 || a == SIGKILL || a == SIGSTOP || r->r10 != 8) return -EINVAL;
        struct action old = actions[a];
        int rc = b ? set_action(a, *(struct action *)b) : 0;
        if (!rc && c) *(struct action *)c = old;
        return rc;
    }
    case SYS_rt_sigprocmask: {
        if (r->r10 != 8) return -EINVAL;
        uint64_t previous = mask;
        if (b) {
            uint64_t next = *(uint64_t *)b;
            if (a == SIG_BLOCK) next |= mask;
            else if (a == SIG_UNBLOCK) next = mask & ~next;
            else if (a != SIG_SETMASK) return -EINVAL;
            int rc = set_mask(next);
            if (rc) return rc;
        }
        if (c) *(uint64_t *)c = previous;
        return 0;
    }
    case SYS_rt_sigtimedwait:
        if (r->r10 != 8 || !a) return -EINVAL;
        return timed_wait(*(uint64_t *)a, (void *)b, (void *)c);
    case SYS_rt_sigpending: {
        if (b != 8 || !a) return -EINVAL;
        uint64_t pending = 0;
        while (pending != mask) {
            uint64_t test = mask & ~pending;
            int sig = job_call(LPRS_PENDING, test, test >> 32);
            if (sig <= 0) break;
            pending |= 1ull << (sig - 1);
        }
        *(uint64_t *)a = pending;
        return 0;
    }
    case SYS_rt_sigsuspend:
        if (b != 8 || !a) return -EINVAL;
        suspend_mask = mask;
        suspended = 1;
        if (set_mask(*(uint64_t *)a)) return -EIO;
        __attribute__((fallthrough));
    case SYS_pause:
        while (!job_interrupted())
            if (job_wait(SIGNAL_CHANGED, PACHA_FOREVER)) break;
        return -EINTR;
    case SYS_rt_sigreturn: return restore(r);
    default: return -ENOSYS;
    }
}

int signal_swap(uint64_t next, uint64_t *old)
{
    if (old) *old = mask;
    return set_mask(next);
}

uint64_t signal_mask(void) { return mask; }
