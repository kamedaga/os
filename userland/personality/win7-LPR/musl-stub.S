#include "syscall-frame.h"

.text
.globl copy_low
copy_low:
    push %rdi
    push %rsi
    mov %rcx, %rsi
    mov %rdx, %rcx
    xor %edi, %edi
    rep movsb
    pop %rsi
    pop %rdi
    ret


.globl launch_elf
launch_elf:
    mov %rdx, %rsp
    xor %ebp, %ebp
    xor %edx, %edx
    jmp *%rcx

.globl zpoline_entry
zpoline_entry:
    lea -WIN7_SYSCALL_RED_ZONE(%rsp), %rsp
    pushfq
    cld
    push %rcx
    push %rdx
    push %r8
    push %r9
    push %r10
    push %rdi
    push %rsi
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rsp, %r11
    sub $608, %rsp
    and $-16, %rsp
    mov %r11, WIN7_SYSCALL_REGISTER_FRAME(%rsp)
    fxsave64 64(%rsp)
    mov %rsp, %rcx
    mov %rax, %rdx
    cmp $59, %rax
    je .Ldispatch_process
    cmp $56, %rax
    jb .Ldispatch_check_wait
    cmp $58, %rax
    jbe .Ldispatch_process
.Ldispatch_check_wait:
    cmp $61, %rax
    je .Ldispatch_process
    cmp $130, %rax
    je .Ldispatch_process
    cmp $271, %rax
    je .Ldispatch_process
    call dispatch
    jmp .Lcheck_signals
.Ldispatch_process:
    /* Process transitions run away from the guest stack whose ownership
       they may change. The normal syscall frame stays on the guest stack. */
    mov %rax, WIN7_SYSCALL_RESULT(%rsp)
    call win7_native_stack
    mov %rsp, %rcx
    mov WIN7_SYSCALL_RESULT(%rsp), %rdx
    mov %rax, %rsp
    and $-16, %rsp
    sub $48, %rsp
    mov %rcx, 32(%rsp)
    call dispatch
    mov 32(%rsp), %rsp
.Lcheck_signals:
    mov WIN7_SYSCALL_SIGNAL_STACK(%rsp), %r11
    test %r11, %r11
    jz .Lreturn_guest
    mov %rax, WIN7_SYSCALL_RESULT(%rsp)
    mov %rsp, %rcx
    mov %r11, %rsp
    and $-16, %rsp
    sub $48, %rsp
    mov %rcx, 32(%rsp)
    call win7_deliver_signal
    mov 32(%rsp), %rsp
    mov WIN7_SYSCALL_RESULT(%rsp), %rax
.Lreturn_guest:
    fxrstor64 64(%rsp)
    mov WIN7_SYSCALL_REGISTER_FRAME(%rsp), %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    pop %rsi
    pop %rdi
    pop %r10
    pop %r9
    pop %r8
    pop %rdx
    pop %rcx
    popfq
    lea WIN7_SYSCALL_RED_ZONE(%rsp), %rsp
    jmp *%rcx

.globl win7_signal_restorer
win7_signal_restorer:
    mov $15, %eax
    lea .Linvalid_signal_return(%rip), %rcx
    jmp zpoline_entry
.Linvalid_signal_return:
    ud2

.globl win7_resume_clone
win7_resume_clone:
    mov %rsp, 24(%rcx)
    mov 0(%rcx), %r11
    mov 16(%rcx), %r9
    mov 8(%rcx), %rsp
    mov %r11, %rcx
    xor %eax, %eax
    jmp *%r11

.globl win7_resume_fork
win7_resume_fork:
    mov %rcx, %rsp
    xor %eax, %eax
    jmp .Lreturn_guest

.globl win7_resume_vfork
win7_resume_vfork:
    mov %rsp, 24(%rcx)
    mov %rdx, %rsp
    xor %eax, %eax
    jmp .Lreturn_guest

.globl win7_exit_on_native_stack
win7_exit_on_native_stack:
    mov 24(%rcx), %rsp
    and $-16, %rsp
    sub $32, %rsp
    call win7_finish_thread
    ud2

.globl win7_enter_interrupt
win7_enter_interrupt:
    and $-16, %rsp
    sub $32, %rsp
    call win7_deliver_interrupt
    ud2
