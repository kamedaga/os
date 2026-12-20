/* QEMUのMultiboot入口から最初の2 MiBを恒等写像し、試験用Cを64ビットで呼ぶ。
 * 本体の起動コードには含めない。 */
.section .boot,"ax"
.code32
.global _start
.align 4
.long 0x1badb002, 0, -0x1badb002
_start:
    cli
    mov $stack_top, %esp
    mov $boot_pdpt+3, %eax
    mov %eax, boot_root
    mov $boot_pd+3, %eax
    mov %eax, boot_pdpt
    movl $0x83, boot_pd
    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4
    mov $boot_root, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x900, %eax
    wrmsr
    mov %cr0, %eax
    or $0x80010000, %eax
    mov %eax, %cr0
    lgdt gdt_ptr
    ljmp $8, $long_mode

.code64
long_mode:
    mov $16, %eax
    mov %ax, %ds
    mov %ax, %ss
    mov %ax, %es
    mov $stack_top, %esp
    call paging_test
    outl %eax, $0xf4
    hlt

.align 8
gdt:
    .quad 0, 0x00af9a000000ffff, 0x00cf92000000ffff
gdt_ptr:
    .word 23
    .long gdt

.bss
.align 4096
.global boot_root
boot_root: .skip 4096
boot_pdpt: .skip 4096
boot_pd: .skip 4096
.skip 16384
stack_top:
.section .note.GNU-stack,"",@progbits
