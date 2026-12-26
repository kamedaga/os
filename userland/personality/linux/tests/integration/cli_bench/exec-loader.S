/* SPDX-License-Identifier: MIT */
/* Use the same source for a PIE and its PT_INTERP. Only the interpreter
 * may print the marker. Its last page must remain readable after the
 * exec bundle reply has released FileD's own reference. */
.text
.global _start
_start:
#ifdef INTERPRETER
    lea message(%rip), %rsi
    cmpb $'l', (%rsi)
    jne fail
    mov $1, %eax
    mov $1, %edi
    mov $(end - message), %edx
    syscall
    xor %edi, %edi
    jmp exit
#endif
fail:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall

#ifdef INTERPRETER
.section .rodata
    .space 5 * 1024 * 1024
message:
    .ascii "loader passed\n"
end:
#endif
.section .note.GNU-stack,"",@progbits
