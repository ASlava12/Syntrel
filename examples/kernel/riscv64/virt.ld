OUTPUT_ARCH(riscv)
ENTRY(_start)
MEMORY { ram (rwx) : ORIGIN = 0x80000000, LENGTH = 16M }
SECTIONS {
    /DISCARD/ : { *(.stack_sizes) }
    .text : { KEEP(*(.text.start))
        . = ALIGN(DEFINED(syntrel_entry_stack_as_work) ? 4096 : 4);
        user_begin = .;
        *(.user.entry)
        work_begin = .;
        work.o(.text .text.*)
        */work.o(.text .text.*)
        work_end = .;
        . = ALIGN(DEFINED(syntrel_entry_stack_as_work) ? 4096 : 4);
        user_end = .;
        *(.text .text.*) } > ram
    .rodata : ALIGN(8) {
        . = ALIGN(DEFINED(syntrel_entry_stack_as_work) ? 4096 : 8);
        user_data_begin = .;
        work.o(.rodata .rodata.* .srodata .srodata.* .lang_stack)
        */work.o(.rodata .rodata.* .srodata .srodata.* .lang_stack)
        . = ALIGN(DEFINED(syntrel_entry_stack_as_work) ? 4096 : 4);
        user_data_end = .;
        *(.rodata .rodata.* .srodata .srodata.* .lang_stack) } > ram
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
    .program_pool (NOLOAD) : ALIGN(4096) { *(.program_pool) }
    .task_pool (NOLOAD) : ALIGN(4096) { *(.task_pool) } > ram
    .tables (NOLOAD) : ALIGN(4096) { *(.tables) } > ram
    .trap_stack (NOLOAD) : ALIGN(16) {
        trap_stack_bottom = .;
        . += 16K;
        trap_stack_top = .;
    } > ram
    ASSERT(stack_top - stack_bottom >= 16K, "kernel stack too small")
    ASSERT(trap_stack_top - trap_stack_bottom >= 16K, "trap stack too small")
    ASSERT(trap_stack_top <= 0x801df000, "kernel exceeds Sv39 bootstrap window")
}
