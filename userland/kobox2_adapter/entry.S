/* SPDX-License-Identifier: MIT */
#include "stack_layout.h"
.text
.global _start
_start:
    /* Relocate the freestanding launcher before any ordinary C entry. */
    and $-16, %rsp
    lea __ehdr_start(%rip), %rdi
    call ph_relocate_self
    /* 通知先FDを所有できるよう、初期スレッドから実行用スレッドを起こす。 */
    lea ph_boot_stack_end(%rip), %rdi
    call ph_start_main
    ud2
.global ph_main_entry
ph_main_entry:
    call ph_main
    ud2
.global ph_thread_entry
ph_thread_entry:
    call ph_thread_body
    ud2
.bss
.balign 4096
.global ph_boot_stack
ph_boot_stack:
    .skip PH_THREAD_STACK_SIZE
ph_boot_stack_end:
.section .note.GNU-stack,"",@progbits
