/* ゲストのred zoneはcall %raxの戻り番地1語だけを使う。
 * GSはgateの先頭を指す。FSはC側でnativeとゲストの間を切り替える。 */
.text
.globl zpoline_start, zpoline_entry, zpoline_resume, zpoline_end
/* 初回も配送を許可する前に専用スタックへ移る。native の起動フレームが
 * シグナルハンドラの復帰先になることを防ぐ。 */
.type zpoline_start,@function
zpoline_start:
    mov %rdi,%rsp
    call zpoline_enable
    jmp zpoline_resume
.size zpoline_start,.-zpoline_start

/* GSはLPR専用。自己参照の不一致は保存前に専用の例外スタックで処理する。
 * pushfqはshimがpopした戻り番地の1語だけを再利用する。 */
.globl zpoline_entry_fsgsbase
.type zpoline_entry_fsgsbase,@function
zpoline_entry_fsgsbase:
    pushfq
    rdgsbase %r11
    test %r11,%r11
    jz .Lbad_gs
    cmp %gs:160,%r11
    jne .Lbad_gs
    pop %r11
    jmp .Lsave_guest
.Lbad_gs:
    int3
    jmp .Lbad_gs
.size zpoline_entry_fsgsbase,.-zpoline_entry_fsgsbase

.type zpoline_entry,@function
zpoline_entry:
    pushfq
    pop %r11
/* ENTER が GS を復元済み。ゲストのスタックは検査前に参照しない。 */
.globl zpoline_intercept
zpoline_intercept:
.Lsave_guest:
    mov %rcx,%gs:0
    mov %rsp,%gs:8
    mov %gs:160,%rsp
    cld
    mov %r11,16(%rsp)
    mov %rax,40(%rsp)
    mov %rbx,48(%rsp)
    mov %rcx,56(%rsp)
    mov %rdx,64(%rsp)
    mov %rdi,72(%rsp)
    mov %rsi,80(%rsp)
    mov %rbp,88(%rsp)
    mov %r8,96(%rsp)
    mov %r9,104(%rsp)
    mov %r10,112(%rsp)
    mov %r11,120(%rsp)
    mov %r12,128(%rsp)
    mov %r13,136(%rsp)
    mov %r14,144(%rsp)
    mov %r15,152(%rsp)
    fxsave64 176(%rsp)
    mov %rsp,%rdi
    call zpoline_dispatch
/* 初回の起動、fork、シグナル配送後も同じ復帰経路を使う。 */
zpoline_resume:
    cld
    mov %gs:160,%rsp
    cmpq $0,168(%rsp)
    je .Lrestore
    mov %rsp,%rdi
    call zpoline_deliver
    jmp zpoline_resume
.Lrestore:
    cmpb $0,linux_pku(%rip)
    je .Ldirect
    mov %rsp,%rdi
    call zpoline_enter
.Ldirect:
    fxrstor64 176(%rsp)
    mov 40(%rsp),%rax
    mov 48(%rsp),%rbx
    mov 56(%rsp),%rcx
    mov 64(%rsp),%rdx
    mov 72(%rsp),%rdi
    mov 80(%rsp),%rsi
    mov 88(%rsp),%rbp
    mov 96(%rsp),%r8
    mov 104(%rsp),%r9
    mov 112(%rsp),%r10
    mov 120(%rsp),%r11
    mov 128(%rsp),%r12
    mov 136(%rsp),%r13
    mov 144(%rsp),%r14
    mov 152(%rsp),%r15
    pushq 16(%rsp)
    popfq
    mov 8(%rsp),%rsp
    jmp *%gs:0
zpoline_end:
.size zpoline_entry,.-zpoline_entry
.section .note.GNU-stack,"",@progbits
