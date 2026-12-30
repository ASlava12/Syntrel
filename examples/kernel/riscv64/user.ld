OUTPUT_ARCH(riscv)
ENTRY(_user)
PHDRS {
    code PT_LOAD FLAGS(5);
    constants PT_LOAD FLAGS(4);
}
SECTIONS {
    . = 0x80100000;
    .text : { KEEP(*(.text.entry)) *(.text .text.*) } :code
    ASSERT(SIZEOF(.text) <= 16K, "user code exceeds 16 KiB")
    . = 0x80110000;
    .rodata : { *(.rodata .rodata.* .srodata .srodata.* .lang_stack) } :constants
    ASSERT(SIZEOF(.rodata) <= 16K, "user constants exceed 16 KiB")
    .data : { *(.data .data.* .sdata .sdata.* .bss .bss.* .sbss .sbss.* COMMON) }
    ASSERT(SIZEOF(.data) == 0, "writable globals are not supported")
    /DISCARD/ : { *(.riscv.attributes .comment) }
}
