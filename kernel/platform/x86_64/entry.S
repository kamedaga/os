/* 最初のcallから自前のスタックを使う。LimineのスタックはCR3切替後に残らない。 */
.section .text
.global _start
_start:
    cli
    cld
    lea boot_stack_top(%rip), %rsp
    xor %ebp, %ebp
    call kernel_main
    ud2

/* LimineのMP記録は旧写像上にある。引数を取り出した後はスタックに触れず、
 * NXを有効にしてからBSPが作った変換表と自CPUのスタックへ移る。 */
.global ap_entry
ap_entry:
    cli
    cld
    mov 24(%rdi), %rdi
    mov $0xc0000080, %ecx
    rdmsr
    or $0x800, %eax
    wrmsr
    mov %cr4, %rax
    and $-129, %rax
    mov %rax, %cr4
    mov ap_root(%rip), %rax
    mov %rax, %cr3
    lea kernel_stacks(%rip), %rax
    mov (%rax,%rdi,8), %rsp
    xor %ebp, %ebp
    call ap_main
    ud2

.global load_tables
load_tables:
    lgdt (%rdi)
    pushq $8
    lea 1f(%rip), %rax
    pushq %rax
    lretq
1:
    mov $16, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    xor %eax, %eax
    mov %ax, %fs
    mov %ax, %gs
    mov $40, %ax
    ltr %ax
    lidt (%rsi)
    ret

/* 例外番号から入口を引けるよう各スタブを16バイトに揃える。
 * CPUがエラーコードを積まないベクタだけ0を補い、共通の退避形式にする。 */
.balign 16
.global trap_stubs
trap_stubs:
.set vec, 0
.rept 256
    .if !(vec == 8 || (vec >= 10 && vec <= 14) || vec == 17 || vec == 21 || vec == 29 || vec == 30)
        pushq $0
    .endif
    pushq $vec
    jmp trap_common
    .balign 16
    .set vec, vec + 1
.endr

/* IRQではRCXとR11を含めた全レジスタが中断された命令列の一部。 */
.macro save_general
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rbp
    push %rsi
    push %rdi
    push %rdx
    push %rcx
    push %rbx
    push %rax
.endm

trap_common:
    cld
    save_general
    testb $3, 144(%rsp)
    jz kernel_trap
    /* NMI・二重障害・機械検査の診断はGSに依存させない。 */
    mov 120(%rsp), %rsi
    cmp $2, %rsi
    je kernel_trap
    cmp $8, %rsi
    je kernel_trap
    cmp $18, %rsi
    je kernel_trap
    swapgs
    lfence
    mov 128(%rsp), %rdx
    mov %cr2, %rcx
    mov %rsp, %rbx
    pushq $0
    pushq $0
    pushq 152(%rbx)
    pushq 160(%rbx)
    pushq 136(%rbx)
    mov %rsp, %rdi
    and $-16, %rsp
    call user_trap
    ud2

kernel_trap:
    mov %rsp, %rbx
    mov %rsp, %rdi
    mov %cr2, %rsi
    and $-16, %rsp
    call trap_dispatch
    mov %rbx, %rsp
    pop %rax
    pop %rbx
    pop %rcx
    pop %rdx
    pop %rdi
    pop %rsi
    pop %rbp
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    add $16, %rsp
    iretq

.section .bss
.balign 4096
.global boot_guard, boot_stack_top
boot_guard:
    .skip 4096
    .skip 65536
boot_stack_top:
.section .note.GNU-stack,"",@progbits

.section .text
.global syscall_entry
syscall_entry:
    /* FMASKで割込みと単一ステップを禁止済み。ユーザーRSPを使わず、
     * GSをCPU固有領域に交換してから退避先とスタックを参照する。 */
    swapgs
    lfence
    mov %rsp, %gs:8
    mov %gs:16, %rsp
    save_general
    pushq $0
    pushq $0
    push %r11
    pushq %gs:8
    push %rcx
    mov %rsp, %rdi
    call user_syscall
    ud2

.macro restore_general
    mov 40(%rdi), %rax
    mov 48(%rdi), %rbx
    mov 64(%rdi), %rdx
    mov 80(%rdi), %rsi
    mov 88(%rdi), %rbp
    mov 96(%rdi), %r8
    mov 104(%rdi), %r9
    mov 112(%rdi), %r10
    mov 128(%rdi), %r12
    mov 136(%rdi), %r13
    mov 144(%rdi), %r14
    mov 152(%rdi), %r15
.endm

.global syscall_return
syscall_return:
    /* 同一 syscall の直帰専用。RCX と R11 には valid_context が検査した
     * 下半分の RIP と RFLAGS を使う。SYSRET の #GP を避けるため、
     * 未検査の汎用レジスタから復帰先を復元してはならない。 */
    mov 0(%rdi), %rcx
    mov 16(%rdi), %r11
    restore_general
    mov 8(%rdi), %rsp
    mov 72(%rdi), %rdi
    swapgs
    sysretq

.global user_return
user_return:
    /* 初回と再開で同じIRETフレームを使う。特権レベルと選択子は固定。
     * RSPを最後までカーネル側に保ち、途中で例外が発生しても退避可能にする。 */
    pushq $0x1b
    pushq 8(%rdi)
    pushq 16(%rdi)
    pushq $0x23
    pushq 0(%rdi)
    mov 56(%rdi), %rcx
    mov 120(%rdi), %r11
    restore_general
    mov 72(%rdi), %rdi
    swapgs
    iretq
