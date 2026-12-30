OUTPUT_ARCH(riscv)
ENTRY(_user)
PHDRS {
    code PT_LOAD FLAGS(5);
    constants PT_LOAD FLAGS(4);
    writable PT_LOAD FLAGS(6);
}
SECTIONS {
    . = 0x80100000;
    .text : { KEEP(*(.text.entry)) *(.text .text.*) } :code
    ASSERT(SIZEOF(.text) <= 64K, "user code exceeds 64 KiB")
    . = 0x80110000;
    .rodata : { *(.rodata .rodata.* .srodata .srodata.* .lang_stack) } :constants
    ASSERT(SIZEOF(.rodata) <= 64K, "user constants exceed 64 KiB")
    . = 0x80120000;
    .data : { *(.data .data.* .sdata .sdata.*) } :writable
    .bss (NOLOAD) : { *(.bss .bss.* .sbss .sbss.* COMMON) } :writable
    ASSERT(. <= 0x80130000, "user data and BSS exceed 64 KiB")
    /DISCARD/ : { *(.riscv.attributes .comment .stack_sizes) }
}
