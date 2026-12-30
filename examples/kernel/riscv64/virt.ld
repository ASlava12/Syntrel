OUTPUT_ARCH(riscv)
ENTRY(_start)
MEMORY { ram (rwx) : ORIGIN = 0x80000000, LENGTH = 16M }
SECTIONS {
    .text : { KEEP(*(.text.start))
        work_begin = .;
        *work.o(.text .text.*)
        work_end = .;
        *(.text .text.*) } > ram
    .rodata : { *(.rodata .rodata.* .srodata .srodata.* .lang_stack) } > ram
    .data : { *(.data .data.* .sdata .sdata.*) } > ram
    .bss (NOLOAD) : ALIGN(8) {
        bss_start = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(8);
        bss_end = .;
    } > ram
    .stack (NOLOAD) : ALIGN(16) {
        stack_bottom = .;
        . += 64K;
        stack_top = .;
    } > ram
    .task_stack (NOLOAD) : ALIGN(16) { *(.task_stack) } > ram
    .trap_stack (NOLOAD) : ALIGN(16) {
        trap_stack_bottom = .;
        . += 16K;
        trap_stack_top = .;
    } > ram
}
