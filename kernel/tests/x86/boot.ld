ENTRY(_start)
SECTIONS {
    . = 0x100000;
    .text : { *(.boot) *(.text*) }
    .rodata : { *(.rodata*) }
    . = ALIGN(4096);
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    ASSERT(. < 0x200000, "test exceeds identity mapping")
    /DISCARD/ : { *(.eh_frame*) *(.comment*) *(.note*) }
}
