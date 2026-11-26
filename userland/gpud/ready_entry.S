/* SPDX-License-Identifier: MIT */
.text
.global gpud_ready_native_entry
.type gpud_ready_native_entry,@function
gpud_ready_native_entry:
 pop %rdi
 pop %rax
 and $-16,%rsp
 call *%rax
 mov $12,%eax
 xor %edi,%edi
 syscall
 ud2
.size gpud_ready_native_entry,.-gpud_ready_native_entry
.section .note.GNU-stack,"",@progbits
