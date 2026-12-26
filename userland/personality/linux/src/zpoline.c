#define _GNU_SOURCE
#include "seccomp.h"
#include "runtime.h"
#include "../../include/personality/zpoline_shim.h"
#include <cpuid.h>
#include <pacha/invoke.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct gate;
extern _Noreturn void zpoline_start(struct gate *);
extern void zpoline_entry(void);
extern void zpoline_entry_fsgsbase(void);
extern _Noreturn void zpoline_resume(void);
extern char zpoline_end[];

/* 起動時に一度だけ選択する。カーネルは全CPUでCPUIDとCR4を一致させる。 */
static bool fsgsbase;

bool linux_pku;
extern void zpoline_intercept(void);

int install_zpoline(void)
{
    /* NULLをCのポインタとして参照せず、完成したRXページだけを0番地に置く。 */
    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return -1;
    memset(page, LPR_ZPOLINE_NOP_BYTE, LPR_ZPOLINE_SHIM_OFFSET);
    unsigned a, b, c, d;
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
        fsgsbase = b & bit_FSGSBASE;
        linux_pku = (c & (1u << 3)) && (c & (1u << 4));
    }
    if (linux_pku) {
        /* call の戻り番地はカーネルが GS を復元してから取り出す。 */
        page[LPR_ZPOLINE_SHIM_OFFSET] = 0x0f;
        page[LPR_ZPOLINE_SHIM_OFFSET + 1] = 0x05;
    } else {
        lpr_write_zpoline_shim(page, (uintptr_t)(fsgsbase ? zpoline_entry_fsgsbase : zpoline_entry));
    }
    struct pacha_value result;
    struct pacha_move move = {{(uintptr_t)page, 4096}, 0};
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC) ||
        pacha_sys_memory_move(PACHA_LIBC_SELF, move, &result)) {
        munmap(page, 4096);
        return -1;
    }
    return 0;
}

struct gate {
    registers guest;
    struct gate *self;
    uint64_t pending;
    _Alignas(16) unsigned char fp[512];
    uintptr_t native_fs;
    int pid, tid;
    int sender[64];
};
_Static_assert(offsetof(registers, r15) == 152 && offsetof(struct gate, self) == 160 &&
               offsetof(struct gate, pending) == 168 && offsetof(struct gate, fp) == 176,
               "gate.S and pacha_context layout");

struct stacks {
    _Alignas(16) unsigned char calls[128 * 1024];
    struct gate gate;
    _Alignas(16) unsigned char signals[128 * 1024];
    _Alignas(16) struct pacha_signal_frame frame;
};
static _Thread_local struct stacks *stack;

static void switch_fs(struct gate *g, uintptr_t fs)
{
    if (fsgsbase)
        __asm__ volatile("wrfsbase %0" : : "r"(fs) : "memory");
    else if (pacha_sys_thread_tls((struct pacha_tls){fs, (uintptr_t)g}))
        _Exit(126);
}

static _Noreturn void exception(struct pacha_signal_frame *);

/* 保留の確認後、SYSCALLの直前までに配送された信号でも眠らないようにする。
 * カーネルへ入った後は通常のfutex取消に任せ、確定した結果は書き換えない。 */
extern char zpoline_wait_check[], zpoline_wait_entered[];

long interruptible_futex_wait(struct pacha_futex_wait wait)
{
    register uint64_t bytes __asm__("r10") = sizeof wait;
    register uint64_t out __asm__("r8") = 0;
    register uint64_t capacity __asm__("r9") = 0;
    long result = PACHA_SYS_FUTEX;
    __asm__ volatile(
        "zpoline_wait_check: cmpq $0, %[pending]\n"
        "jne 1f\n"
        "syscall\n"
        "zpoline_wait_entered: jmp 2f\n"
        "1: mov %[cancelled], %%rax\n"
        "2:"
        : "+a"(result)
        : [pending]"m"(stack->gate.pending), [cancelled]"i"(PACHA_CANCELLED),
          "D"(PACHA_FUTEX_WAIT), "S"((long)PACHA_NO_FD), "d"(&wait),
          "r"(bytes), "r"(out), "r"(capacity)
        : "rcx", "r11", "cc", "memory");
    return result;
}

_Noreturn void zpoline_enter(struct gate *g)
{
    struct pacha_domain domain = {(uintptr_t)zpoline_intercept, g->guest};
    /* native GS はカーネルが別に保持する。ゲストには gate を公開しない。 */
    domain.context.gs = 0;
    /* ここでは FS は既にゲスト。浮動小数点の復元後は libc を通らない。 */
    __asm__ volatile("fxrstor64 %0" : : "m"(g->fp) : "memory");
    pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_ENTER, PACHA_NO_FD,
                 &domain, sizeof domain, NULL, 0);
    switch_fs(g, g->native_fs);
    _Exit(126);
}

void zpoline_dispatch(struct gate *g)
{
    /* ゲストのWRFSBASEはarch_prctlを通らない。保留信号の配送にも実値が要る。 */
    if (fsgsbase)
        __asm__ volatile("rdfsbase %0" : "=r"(g->guest.fs) : : "memory");

    /* ID はこのスレッドの実行中は不変。fork の子も enter_linux で更新する。
     * この経路ではゲストFSのままなのでnative TLSやlibcには触れない。 */
    bool filtered = seccomp_enabled();
    if (!linux_pku && !filtered && (g->guest.rax == SYS_getpid || g->guest.rax == SYS_gettid)) {
        g->guest.rax = g->guest.rax == SYS_getpid ? g->pid : g->tid;
        return;
    }
    switch_fs(g, g->native_fs);
    long syscall = g->guest.rax;
    /* 各Threadは自分の資格情報を参照中は保持する。変更は新しい記録への
     * 差し替えなので、値を返すだけなら共有のFD表も排他も必要ない。 */
    if (!linux_pku && !filtered && (syscall == SYS_getuid || syscall == SYS_geteuid ||
                      syscall == SYS_getgid || syscall == SYS_getegid)) {
        g->guest.rax = credential_call(&g->guest);
        signal_result(syscall, g->guest.rax);
        switch_fs(g, g->guest.fs);
        return;
    }
    runtime_lock();
    if (linux_pku && g->guest.rip == LPR_ZPOLINE_SHIM_OFFSET + 2) {
        const void *slot = (void *)g->guest.rsp;
        if (!guest_accessible(slot, sizeof(uintptr_t), PACHA_VM_READ)) _Exit(126);
        memcpy(&g->guest.rip, slot, sizeof(uintptr_t));
        g->guest.rsp += sizeof(uintptr_t);
        g->guest.rcx = g->guest.rip;
    }
    /* ロック待ちの間に別スレッドが TSYNC した場合も反映する。 */
    long result = seccomp_enabled() ? seccomp_filter(&g->guest) : dispatch(&g->guest);
    /* musl の __unmapself は自分のスタックを外した直後に exit(0) する。
     * 次の call %rax が戻り番地を置けない場合だけ、同じ終了処理へ直接進む。 */
    if (syscall == SYS_munmap && !result &&
        g->guest.rsp - 8 - g->guest.rdi < g->guest.rsi) {
        static const unsigned char exit_zero[] = {
            0x48, 0x31, 0xff,                 /* xor %rdi,%rdi */
            0xb8, SYS_exit, 0, 0, 0,          /* mov $SYS_exit,%eax */
            LPR_ZPOLINE_PATCH_TO0, LPR_ZPOLINE_PATCH_TO1
        };
        const void *next = (const void *)g->guest.rip;
        if (guest_accessible(next, sizeof exit_zero, PACHA_VM_READ | PACHA_VM_EXEC) &&
            !memcmp(next, exit_zero, sizeof exit_zero)) {
            g->guest.rax = SYS_exit;
            g->guest.rdi = 0;
            if (seccomp_enabled()) {
                g->guest.rip += sizeof exit_zero;
                result = seccomp_filter(&g->guest);
            } else {
                thread_call(&g->guest);
            }
        }
    }
    signal_result(syscall, result);
    g->guest.rax = result;
    runtime_unlock();
    switch_fs(g, g->guest.fs);
}

void zpoline_deliver(struct gate *g)
{
    switch_fs(g, g->native_fs);
    runtime_lock();
    unsigned bit = __builtin_ctzll(__atomic_load_n(&g->pending, __ATOMIC_RELAXED));
    int sender = g->sender[bit];
    __atomic_fetch_and(&g->pending, ~(1ull << bit), __ATOMIC_RELAXED);
    receive_signal(&g->guest, bit + 1, sender);
    runtime_unlock();
    switch_fs(g, g->guest.fs);
}

static _Noreturn void exception(struct pacha_signal_frame *frame)
{
    struct stacks *s = (void *)((char *)frame - offsetof(struct stacks, frame));
    struct gate *g = &s->gate;
    switch_fs(g, g->native_fs);
    registers *r = &frame->context;
    if (!frame->signal.number) {
        if (!linux_pku && fsgsbase && r->gs != (uintptr_t)g) {
            fputs("lpr: GS is reserved for syscall entry\n", stderr);
            _Exit(126);
        }
        fprintf(stderr, "lpr: exception %lu at %lx address %lx\n", frame->vector, r->rip, frame->address);
        _Exit(128 + (frame->vector == 6 ? 4 : 11));
    }
    /* 入口やdispatchの途中ではロックを再取得せず、Linuxのレジスタが
     * 揃ってから配送する。復帰中なら保留ビットの検査からやり直す。 */
    if (r->rip < 4096 ||
        (r->rip >= (uintptr_t)zpoline_start && r->rip < (uintptr_t)zpoline_end) ||
        (r->rsp >= (uintptr_t)s->calls && r->rsp <= (uintptr_t)g)) {
        unsigned bit = frame->signal.number - 1;
        /* 同じ番号は最初の送信者を保持する。例外フレームは再入しない。 */
        if (!(__atomic_load_n(&g->pending, __ATOMIC_RELAXED) & (1ull << bit))) {
            g->sender[bit] = frame->signal.value;
            __atomic_fetch_or(&g->pending, 1ull << bit, __ATOMIC_RELAXED);
        }
        if (r->rip >= (uintptr_t)zpoline_wait_check && r->rip < (uintptr_t)zpoline_wait_entered)
            r->rip = (uintptr_t)zpoline_wait_check;
        if (r->rip >= (uintptr_t)zpoline_resume && r->rip < (uintptr_t)zpoline_end)
            r->rip = (uintptr_t)zpoline_resume;
    } else {
        runtime_lock();
        receive_signal(r, frame->signal.number, frame->signal.value);
        runtime_unlock();
    }
    struct pacha_signal_state old;
    pacha_sys_thread_signal_state((struct pacha_signal_state){.restore = (uintptr_t)frame}, &old);
    _Exit(126);
}

_Noreturn void enter_linux(registers r)
{
    if (!stack) stack = malloc(sizeof *stack);
    if (!stack) _Exit(126);
    struct gate *g = &stack->gate;
    g->guest = r;
    g->self = g;
    g->pid = process_id();
    g->tid = thread_id();
    g->pending = 0;
    g->native_fs = (uintptr_t)__builtin_thread_pointer();
    __asm__ volatile("fxsave64 %0" : "=m"(g->fp));
    zpoline_start(g);
}

void zpoline_enable(struct gate *g)
{
    /* 新規スレッドとforkの子は最初の復帰前にGSも登録する。 */
    if (fsgsbase)
        __asm__ volatile("wrgsbase %0" : : "r"(g) : "memory");
    /* Supervisorの状態変更は返信まで完了させる。Linuxの待機は通知端点で
     * 起こし、通知端点を持たないfutexだけは直接割り込めるようにする。 */
    struct pacha_value defer = {PACHA_DEFER_IPC | PACHA_DEFER_WAIT};
    struct pacha_signal_state old, handler = {
        .handler = (uintptr_t)exception, .restore = (uintptr_t)(&stack->frame + 1)
    };
    if (pacha_sys_thread_signal_defer(defer) || pacha_sys_thread_signal_state(handler, &old))
        _Exit(126);
    switch_fs(g, g->guest.fs);
}

void disable_linux_signals(void)
{
    struct pacha_signal_state old;
    if (pacha_sys_thread_signal_state((struct pacha_signal_state){0}, &old)) _Exit(126);
}

void release_linux_stacks(void)
{
    free(stack);
    stack = NULL;
}
