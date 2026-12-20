ENTRY(_start)
SECTIONS {
    . = 0x400000;
    .image : { KEEP(*(.initial)) *(.text*) *(.rodata*) }
    image_end = .;
    .data : { *(.data*) *(.bss*) }
    ASSERT(_start == 0x400000, "Unexpected initial entry")
    ASSERT(SIZEOF(.data) == 0, "Initial image must be read-only")
    /DISCARD/ : { *(.eh_frame*) *(.comment*) *(.note*) }
}
