#include <personality/lpr_signal_stack.h>
#include <pacha/abi.h>
#include "lpr_entry_stack.h"
#include "lpr_clock_entry.h"
#include "lpr_isolation.h"

.text
#include "lpr_thread_page.inc"
#if LPR_ISOLATION_ENABLED
#include "lpr_isolation_gate.inc"
#endif

.globl lpr_syscall_entry
.hidden lpr_syscall_entry
.type lpr_syscall_entry, @function
lpr_syscall_entry:
#if LPR_ISOLATION_ENABLED
    # Entered with the guest PKRU. The gate needs RCX = RDX = 0: keep RDX in
    # R11 (free at entry, as at a SYSCALL) and RAX/RCX in the same two caller
    # stack words the ordinary entry uses. Those stores fault unless RSP names
    # writable guest memory, but nothing after the gate relies on that: a
    # jump straight to the WRPKRU skips them, so RSP is checked before use.
    mov %rdx, %r11
    push %rax
    push %rcx
    LPR_ISOLATION_GATE LPR_ISOLATION_TRUSTED_PKRU
    LPR_ISOLATION_CHECK_GUEST %rsp, %rcx, 0, 16
    # String instructions in the runtime need DF clear. AC and TF are cleared
    # once on a runtime stack; until then they can only fault this process.
    cld
    mov %r11, %rdx
    mov 8(%rsp), %rax
    mov 0(%rsp), %rcx
    add $16, %rsp
#endif
#if LPR_CLOCK_LEAF_ENABLED
    jmp lpr_clock_syscall_leaf
#endif
.hidden lpr_syscall_entry_slow
.globl lpr_syscall_entry_slow
lpr_syscall_entry_slow:
    # Only two transit words touch the caller stack. Capture on an LPR stack
    # before any C call: a Go goroutine can have just 2 KiB of stack in total.
    push %rax
    push %rcx
    # The sole live thread may use its retained private stack without GETTID.
    # The cache is revoked before count can return to 1 after exit/fork/failure;
    # count>1 uses the sequenced CPU page, or GETTID until it is available.
    mov lpr_clock_thread_count(%rip), %rcx
    cmpl $1, (%rcx)
    jne .Lentry_tid
    mov lpr_entry_single_stack_top(%rip), %rax
    test %rax, %rax
    jnz .Lentry_switch
.Lentry_tid:
    LPR_THREAD_READ .Lentry_lock, .Lentry_gettid
.Lentry_gettid:
    mov $PACHA_RUNTIME_SYSCALL_GETTID, %eax
#ifdef LPR_ENTRY_IDENTITY_TEST
    call lpr_entry_test_gettid
#else
    syscall
#endif
    mov %rax, %r11
.Lentry_lock:
    mov $1, %eax
    xchg %eax, lpr_entry_context_lock(%rip)
    test %eax, %eax
    jz .Lentry_find
    pause
    jmp .Lentry_lock
.Lentry_find:
    mov %r11d, %eax
    and $(LPR_ENTRY_INDEX_COUNT-1), %eax
    lea lpr_entry_context_index(%rip), %rcx
    mov (%rcx,%rax,8), %rcx
    test %rcx, %rcx
    jz .Lentry_list
    cmp %r11, 8(%rcx)
    je .Lentry_found
.Lentry_list:
    mov lpr_entry_context_head(%rip), %rcx
.Lentry_next:
    test %rcx, %rcx
    jz .Lentry_bootstrap
    cmp %r11, 8(%rcx)
    je .Lentry_found
    mov 0(%rcx), %rcx
    jmp .Lentry_next
.Lentry_found:
    mov 16(%rcx), %rax
    mov lpr_clock_thread_count(%rip), %r11
    cmpl $1, (%r11)
    jne .Lentry_found_publish_done
    mov %rax, lpr_entry_single_stack_top(%rip)
.Lentry_found_publish_done:
    movl $0, lpr_entry_context_lock(%rip)
    jmp .Lentry_switch
.Lentry_bootstrap:
    movl $0, lpr_entry_context_lock(%rip)
.Lbootstrap_lock:
    mov $1, %eax
    xchg %eax, lpr_entry_bootstrap_lock(%rip)
    test %eax, %eax
    jz .Lbootstrap_stack
    pause
    jmp .Lbootstrap_lock
.Lbootstrap_stack:
    lea lpr_entry_bootstrap_stack+LPR_ENTRY_BOOTSTRAP_BYTES(%rip), %rax
.Lentry_switch:
    mov %rsp, %r11
    mov %rax, %rsp
#if LPR_ISOLATION_ENABLED
    pushq $0x202
    popfq
#endif
    mov 8(%r11), %rax
    mov 0(%r11), %rcx
    lea 16(%r11), %r11
    jmp lpr_syscall_entry_private
.size lpr_syscall_entry, .-lpr_syscall_entry

#include "lpr_clock_entry.inc"

#define LPR_SYSCALL_PRESERVE_FP 1
#define LPR_SYSCALL_ENTRY_NAME lpr_syscall_entry_private
#define LPR_SYSCALL_ENTRY_PRIVATE_STACK 1
#include "lpr_syscall_entry.inc"

.globl lpr_fork_child_entry
.hidden lpr_fork_child_entry
.type lpr_fork_child_entry, @function
lpr_fork_child_entry:
    movq $0, lpr_thread_fast_page(%rip)
    # Fork must not borrow a parent thread's private entry stack.
    movq $0, lpr_entry_single_stack_top(%rip)
    # A child must not borrow a parent syscall-frame identity on bootstrap.
    xor %ebp, %ebp
    call lpr_fork_child_bootstrap
.Lrestore_clone_child:
    mov %rax, %r11
    mov 152(%r11), %rcx
    test %rcx, %rcx
    jz .Lclone_fp_restored
    fxrstor64 (%rcx)
.Lclone_fp_restored:
#if LPR_ISOLATION_ENABLED
    mov 0(%r11), %r15
    mov 8(%r11), %r14
    mov 16(%r11), %r13
    mov 24(%r11), %r12
    mov 32(%r11), %rbp
    mov 40(%r11), %rbx
    mov 56(%r11), %r10
    mov 64(%r11), %r9
    mov 72(%r11), %r8
    mov 80(%r11), %rdi
    mov 88(%r11), %rsi
    xor %eax, %eax
    jmp lpr_isolation_frame_exit
#endif
    mov 120(%r11), %rcx
    mov 0(%r11), %r15
    mov 8(%r11), %r14
    mov 16(%r11), %r13
    mov 24(%r11), %r12
    mov 32(%r11), %rbp
    mov 40(%r11), %rbx
    mov 56(%r11), %r10
    mov 64(%r11), %r9
    mov 72(%r11), %r8
    mov 80(%r11), %rdi
    mov 88(%r11), %rsi
    mov 96(%r11), %rdx
    mov 128(%r11), %rsp
    xor %eax, %eax
    jmp *%rcx
.size lpr_fork_child_entry, .-lpr_fork_child_entry

.globl lpr_clone_thread_entry
.hidden lpr_clone_thread_entry
.type lpr_clone_thread_entry, @function
lpr_clone_thread_entry:
    mov (%rsp), %rdi
    call lpr_clone_thread_bootstrap
    # No further bootstrap-stack access occurs after this publication.
    movl $0, lpr_entry_bootstrap_lock(%rip)
    jmp .Lrestore_clone_child
.size lpr_clone_thread_entry, .-lpr_clone_thread_entry

.globl lpr_trap_entry
.hidden lpr_trap_entry
.type lpr_trap_entry, @function
lpr_trap_entry:
    jmp lpr_syscall_entry
    ret
.size lpr_trap_entry, .-lpr_trap_entry

.globl lpr_async_signal_entry
.hidden lpr_async_signal_entry
.type lpr_async_signal_entry, @function
lpr_async_signal_entry:
#if LPR_ISOLATION_ENABLED
    # The kernel keeps the interrupted PKRU for the entry.
    LPR_ISOLATION_GATE LPR_ISOLATION_TRUSTED_PKRU
    LPR_ISOLATION_DELIVERY_SLOT LPR_ENTRY_ASYNC_FRAME_OFFSET
    pushq $0x202
    popfq
#endif
    # Interrupted Linux RBP is arbitrary, not an owned LPR frame chain.
    # Its original value is already retained in the native signal frame.
    xor %ebp, %ebp
    and $-16, %rsp
    call lpr_linux_async_signal_prepare
#if LPR_ISOLATION_ENABLED
    # The handler start below only reads the guest-stack body.
    mov %rax, %rbx
    LPR_ISOLATION_GATE LPR_ISOLATION_GUEST_PKRU
    mov %rbx, %rax
#endif
.globl lpr_signal_enter_handler
.hidden lpr_signal_enter_handler
lpr_signal_enter_handler:
    mov 16(%rax), %r11
    mov 8(%rax), %rdi
    lea 1056(%rax), %rsi
    lea 1184(%rax), %rdx
    lea -8(%rax), %rsp
    jmp *%r11
.size lpr_async_signal_entry, .-lpr_async_signal_entry

.globl lpr_fault_entry
.hidden lpr_fault_entry
.type lpr_fault_entry, @function
lpr_fault_entry:
#if LPR_ISOLATION_ENABLED
    LPR_ISOLATION_GATE LPR_ISOLATION_TRUSTED_PKRU
    LPR_ISOLATION_DELIVERY_SLOT LPR_ENTRY_FAULT_FRAME_OFFSET
    pushq $0x202
    popfq
#endif
    # Fault handlers run on a dedicated stack. Never follow interrupted
    # Linux frame pointers into the unavailable page that caused the fault.
    xor %ebp, %ebp
    and $-16, %rsp
    call lpr_linux_fault_prepare
    ud2
.size lpr_fault_entry, .-lpr_fault_entry

.globl lpr_async_signal_restorer
.hidden lpr_async_signal_restorer
.type lpr_async_signal_restorer, @function
lpr_async_signal_restorer:
#if LPR_ISOLATION_ENABLED
    # A guest return target: rt_sigreturn through the guarded entry, on a
    # runtime stack, never runtime C code on the guest stack. RCX, which
    # SYSCALL would have clobbered, becomes the address after this "syscall"
    # (seccomp's instruction_pointer for it); rt_sigreturn restores RCX.
    mov $15, %eax
    lea .Lrestorer_syscall_end(%rip), %rcx
    jmp lpr_syscall_entry
.Lrestorer_syscall_end:
#endif
    xor %ebp, %ebp
    mov %rsp, %rdi
    and $-16, %rsp
    call lpr_linux_rt_sigreturn_body
    ud2
.size lpr_async_signal_restorer, .-lpr_async_signal_restorer

.globl lpr_deliver_pending_frame
.hidden lpr_deliver_pending_frame
.type lpr_deliver_pending_frame, @function
lpr_deliver_pending_frame:
    push %rbx
    push %r12
    mov %rdi, %rbx
    mov %rsi, %r12
.Lpending_retry:
    test %r12, %r12
    jz .Lpending_fp_ready
    fxrstor64 (%r12)
.Lpending_fp_ready:
    mov $PACHA_PROCESS_SIGNAL_CTL_DELIVER_PENDING_FRAME, %edi
    mov %rbx, %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    xor %r8d, %r8d
    xor %r9d, %r9d
    mov $PACHA_PROCESS_SYSCALL_SIGNAL_CTL, %eax
    syscall
    cmp $-4096, %rax
    jne .Lpending_done
    # Match the native pager retry contract. A user read faults in the page;
    # retry restores FP again before the kernel can snapshot the user state.
    movb (%rdx), %al
    jmp .Lpending_retry
.Lpending_done:
    pop %r12
    pop %rbx
    ret
.size lpr_deliver_pending_frame, .-lpr_deliver_pending_frame

#if LPR_ISOLATION_ENABLED
# The only exits to the guest. R11 is the frame of a Linux syscall (see
# lpr_syscall_entry.inc), RAX the result, every other GPR but RCX and RDX
# already the guest's. Like the entry, it writes just the two words below the
# guest RSP that the zpoline call and the ordinary entry already use.
.globl lpr_isolation_frame_exit
.hidden lpr_isolation_frame_exit
.type lpr_isolation_frame_exit, @function
lpr_isolation_frame_exit:
    mov 128(%r11), %rcx
    LPR_ISOLATION_CHECK_GUEST %rcx, %rdx, 16, 0
    mov %rax, -16(%rcx)
    mov 120(%r11), %rdx
    mov %rdx, -8(%rcx)
    mov 96(%r11), %r11
    lea -16(%rcx), %rsp
.globl lpr_isolation_guest_exit
.hidden lpr_isolation_guest_exit
# RSP -> RAX, RCX (return address) on the validated guest stack; R11 = RDX.
lpr_isolation_guest_exit:
    LPR_ISOLATION_GATE LPR_ISOLATION_GUEST_PKRU
    mov %r11, %rdx
    pop %rax
    pop %rcx
    # As after SYSCALL, R11 holds RFLAGS, never a runtime value.
    pushfq
    pop %r11
    jmp *%rcx
.size lpr_isolation_frame_exit, .-lpr_isolation_frame_exit

# Reached with an arbitrary PKRU after a gate check failed. Opening the key
# here is needed for the native exit to pass the kernel's gate; a jump to
# this WRPKRU with EAX = 0 only exits as well.
.globl lpr_isolation_violation
.hidden lpr_isolation_violation
.type lpr_isolation_violation, @function
lpr_isolation_violation:
    xor %ecx, %ecx
    xor %edx, %edx
    xor %eax, %eax
    wrpkru
    mov $(128 + 31), %edi
    mov $PACHA_PROCESS_SYSCALL_EXIT, %eax
    syscall
    ud2
    jmp lpr_isolation_violation
.size lpr_isolation_violation, .-lpr_isolation_violation
#endif

.section .note.GNU-stack,"",@progbits
