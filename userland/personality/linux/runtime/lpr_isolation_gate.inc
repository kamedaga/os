/* SPDX-License-Identifier: MIT */
/* Isolated-runtime transitions (ISOLATION.md "Gates"). Included only when
 * LPR_ISOLATION_ENABLED; every WRPKRU in the runtime is in these macros and
 * the build checks the image for any other 0F 01 EF. */
#include <personality/lpr_image_abi.h>

/* Sets PKRU to \value. Clobbers RAX, RCX, RDX. A jump to the WRPKRU with any
 * other EAX reaches the violation, which ends the process. */
.macro LPR_ISOLATION_GATE value
    xor %ecx, %ecx
    xor %edx, %edx
    mov $(\value), %eax
    wrpkru
    cmp $(\value), %eax
    jne lpr_isolation_violation
.endm

/* [\reg - \below, \reg + \above) must lie in the guest range. */
.macro LPR_ISOLATION_CHECK_GUEST reg, scratch, below, above
    cmp $(LPR_LOW_USER_MIN_VA + \below), \reg
    jb lpr_isolation_violation
    movabs $(LPR_ISOLATION_GUEST_END - \above), \scratch
    cmp \scratch, \reg
    ja lpr_isolation_violation
.endm

/* After an entry gate of a native delivery: RDI and RSP must be the frame
 * the kernel delivers this thread's deliveries of this kind at (entry
 * context field \offset), and the frame must carry the kernel's magic.
 * Nothing is written before this passes; a forged jump finds another
 * thread's slot, a copy elsewhere, or a consumed frame. Clobbers RAX, RCX,
 * R11. The list walk does not need the index: deliveries are rare. */
.macro LPR_ISOLATION_DELIVERY_SLOT offset
    cmp %rsp, %rdi
    jne lpr_isolation_violation
    LPR_THREAD_READ .Lslot_lock\@, .Lslot_gettid\@
.Lslot_gettid\@:
    mov $PACHA_RUNTIME_SYSCALL_GETTID, %eax
    syscall
    mov %rax, %r11
    test %r11, %r11
    jle lpr_isolation_violation
.Lslot_lock\@:
    mov $1, %eax
    xchg %eax, lpr_entry_context_lock(%rip)
    test %eax, %eax
    jz .Lslot_find\@
    pause
    jmp .Lslot_lock\@
.Lslot_find\@:
    mov lpr_entry_context_head(%rip), %rcx
.Lslot_next\@:
    test %rcx, %rcx
    jz .Lslot_unlock\@
    cmp %r11, 8(%rcx)
    je .Lslot_match\@
    mov 0(%rcx), %rcx
    jmp .Lslot_next\@
.Lslot_match\@:
    mov \offset(%rcx), %rcx
.Lslot_unlock\@:
    movl $0, lpr_entry_context_lock(%rip)
    test %rcx, %rcx
    jz lpr_isolation_violation
    cmp %rcx, %rdi
    jne lpr_isolation_violation
    movabs $PACHA_PROCESS_SIGNAL_FRAME_MAGIC, %rax
    cmp %rax, (%rdi)
    jne lpr_isolation_violation
.endm
