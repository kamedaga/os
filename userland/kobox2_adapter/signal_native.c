/* SPDX-License-Identifier: MIT */
#include "signal_native.h"
#include "runtime_native.h"
#include "../../abi/include/pacha/invoke.h"
#include <stddef.h>
#include <string.h>

static int signal_state(struct pacha_signal_state state)
{
    struct pacha_signal_state old;
    return pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL_STATE, PACHA_NO_FD,
                        &state, sizeof state, &old, sizeof old);
}

int ph_install_handler(ph_handler handler, uintptr_t stack_top)
{
    return signal_state((struct pacha_signal_state){0, (uintptr_t)handler, stack_top});
}

int ph_notify_thread(int thread, unsigned number)
{
    struct pacha_signal signal = {.number = number};
    int rc = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_SIGNAL, thread,
                        &signal, sizeof signal, NULL, 0);
    /* 同じ番号が既に保留中なら起床要求は届いている。実イベント数はCPUドメインが持つ。 */
    return rc == PACHA_LIMIT ? 0 : rc;
}

_Noreturn void ph_return_signal(struct pacha_signal_frame *frame)
{
    int rc = signal_state((struct pacha_signal_state){.restore = (uintptr_t)frame});
    ph_exit(rc);
}

/* 中断したファイバーのスタックで再開する。FXSAVE領域はファイバーとともに移動し、
 * 復帰先スレッドのFSとGSは上書きしない。IRETQ用の5語は元のred zoneより下に置く。 */
#define OFFSET(field, pos) _Static_assert(offsetof(struct pacha_context, field) == pos, "Context offset: " #field)
OFFSET(rip, 0); OFFSET(rsp, 8); OFFSET(rflags, 16);
OFFSET(rax, 40); OFFSET(rbx, 48); OFFSET(rcx, 56); OFFSET(rdx, 64);
OFFSET(rdi, 72); OFFSET(rsi, 80); OFFSET(rbp, 88);
OFFSET(r8, 96); OFFSET(r9, 104); OFFSET(r10, 112); OFFSET(r11, 120);
OFFSET(r12, 128); OFFSET(r13, 136); OFFSET(r14, 144); OFFSET(r15, 152);
#undef OFFSET
_Static_assert(offsetof(struct ph_interruption, frame.context) == 48, "Signal context offset");

__attribute__((naked, noreturn)) static void resume(void)
{
    __asm__ volatile(
        "mov %rsp, %r12\n"
        "sub $512, %rsp\n"
        "fxsaveq (%rsp)\n"
        "cld\n"
        "call ph_resume_interruption\n"
        "fxrstorq (%rsp)\n"
        "mov %r12, %rsp\n"
        "lea 48(%rsp), %rdi\n"
        "xor %eax, %eax\n"
        "mov %ss, %ax\n"
        "push %rax\n"
        "pushq 8(%rdi)\n"
        "pushq 16(%rdi)\n"
        "mov %cs, %ax\n"
        "push %rax\n"
        "pushq (%rdi)\n"
        "mov 40(%rdi), %rax\n"
        "mov 48(%rdi), %rbx\n"
        "mov 56(%rdi), %rcx\n"
        "mov 64(%rdi), %rdx\n"
        "mov 80(%rdi), %rsi\n"
        "mov 88(%rdi), %rbp\n"
        "mov 96(%rdi), %r8\n"
        "mov 104(%rdi), %r9\n"
        "mov 112(%rdi), %r10\n"
        "mov 120(%rdi), %r11\n"
        "mov 128(%rdi), %r12\n"
        "mov 136(%rdi), %r13\n"
        "mov 144(%rdi), %r14\n"
        "mov 152(%rdi), %r15\n"
        "mov 72(%rdi), %rdi\n"
        "iretq\n");
}

_Noreturn void ph_redirect_signal(struct pacha_signal_frame *frame, uint64_t mask)
{
    struct pacha_context *ctx = &frame->context;
    uintptr_t stack = (ctx->rsp - 128 - sizeof(struct ph_interruption)) & ~(uintptr_t)15;
    struct ph_interruption *record = (void *)stack;
    memcpy(&record->frame, frame, sizeof *frame);
    record->mask = mask;
    ctx->rsp = stack;
    ctx->rdi = stack;
    ctx->rip = (uintptr_t)resume;
    ctx->rflags = 0x202;
    ph_return_signal(frame);
}
