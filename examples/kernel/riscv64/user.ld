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
    ASSERT(SIZEOF(.text) <= 16K, "user code exceeds 16 KiB")
    . = 0x80110000;
    .rodata : { *(.rodata .rodata.* .srodata .srodata.* .lang_stack) } :constants
    ASSERT(SIZEOF(.rodata) <= 16K, "user constants exceed 16 KiB")
    . = 0x80120000;
    .data : { *(.data .data.* .sdata .sdata.*) } :writable
    .bss (NOLOAD) : { *(.bss .bss.* .sbss .sbss.* COMMON) } :writable
    ASSERT(. <= 0x80124000, "user data and BSS exceed 16 KiB")
    /DISCARD/ : { *(.riscv.attributes .comment) }
}
