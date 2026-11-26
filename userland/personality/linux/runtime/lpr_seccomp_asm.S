/* seccomp helpers for the isolated runtime (lpr_seccomp.c, lpr_signal.c). */
.text

/* int64_t lpr_seccomp_copy_in(void *dst, uint64_t src, uint64_t bytes):
 * 0, or -EFAULT when a guest byte is unreadable. Only the load below may
 * recover a fault (lpr_seccomp_copy_fault_target); native COW and paging
 * resolve before the handler considers it. */
.globl lpr_seccomp_copy_in
.hidden lpr_seccomp_copy_in
.type lpr_seccomp_copy_in,@function
lpr_seccomp_copy_in:
    testq %rdx, %rdx
    jz 2f
1:
.globl lpr_seccomp_copy_load
.hidden lpr_seccomp_copy_load
lpr_seccomp_copy_load:
    movb (%rsi), %al
    movb %al, (%rdi)
    incq %rsi
    incq %rdi
    decq %rdx
    jnz 1b
2:
    xorl %eax, %eax
    ret
.globl lpr_seccomp_copy_bad
.hidden lpr_seccomp_copy_bad
lpr_seccomp_copy_bad:
    movq $-14, %rax
    ret
.size lpr_seccomp_copy_in,.-lpr_seccomp_copy_in

/* void lpr_seccomp_capture_xstate(void *area, uint64_t fp_state): the
 * standard-format XSAVE image (x87, SSE, AVX) of the interrupted guest.
 * FP_STATE, when set, is the guest's FXSAVE image from syscall entry; it is
 * reloaded first because the runtime's C code reuses XMM registers. The
 * runtime never executes VEX code, so the upper YMM halves are still the
 * guest's. AREA is 64-byte aligned and zeroed (XSAVE leaves XCOMP_BV and
 * the reserved header bytes alone). */
.globl lpr_seccomp_capture_xstate
.hidden lpr_seccomp_capture_xstate
.type lpr_seccomp_capture_xstate,@function
lpr_seccomp_capture_xstate:
    testq %rsi, %rsi
    jz 1f
    fxrstor64 (%rsi)
1:
    movl $7, %eax
    xorl %edx, %edx
    xsave64 (%rdi)
    ret
.size lpr_seccomp_capture_xstate,.-lpr_seccomp_capture_xstate

/* A vsyscall that seccomp skipped returns as emulate_vsyscall() makes it:
 * RAX the result, popping the caller's return address. Executed by the guest
 * with its own PKRU, on its own stack. */
.globl lpr_seccomp_vsyscall_return
.hidden lpr_seccomp_vsyscall_return
.type lpr_seccomp_vsyscall_return,@function
lpr_seccomp_vsyscall_return:
    ret
.size lpr_seccomp_vsyscall_return,.-lpr_seccomp_vsyscall_return

.section .note.GNU-stack,"",@progbits
