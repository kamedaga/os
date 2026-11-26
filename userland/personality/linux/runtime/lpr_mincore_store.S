.text
.globl lpr_mincore_store
.hidden lpr_mincore_store
.type lpr_mincore_store,@function
lpr_mincore_store:
    testq %rsi, %rsi
    jz 2f
1:
.globl lpr_mincore_store_byte
.hidden lpr_mincore_store_byte
lpr_mincore_store_byte:
    movb $1, (%rdi)
    incq %rdi
    decq %rsi
    jnz 1b
2:
    xorl %eax, %eax
    ret
.globl lpr_mincore_store_bad
.hidden lpr_mincore_store_bad
lpr_mincore_store_bad:
    movq $-14, %rax
    ret
.size lpr_mincore_store,.-lpr_mincore_store
.section .note.GNU-stack,"",@progbits
