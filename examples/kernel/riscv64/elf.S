# Two separately linked, static user programs supplied by the build directory.
.set ELF_TASKS, 1
.equ CODE_VA, 0x80100000
.equ DATA_VA, 0x80110000
.include "tasks.S"

.section .rodata,"a"
.balign 8
first_image:
    .incbin "first.elf"
first_end:
.balign 8
second_image:
    .incbin "second.elf"
second_end:

.section .bss
.balign 16
# One 64-byte record per slot: pc, physical RX bounds, physical R bounds.
programs:
    .zero 128

.section .program_pool,"aw",@nobits
.balign 4096
program_pool:
    .zero 65536

.section .text.start,"ax"
.option push
.option norelax
load_programs:
    addi sp, sp, -256
    sd ra, 248(sp)
    la s2, programs
    la s3, program_pool
    la s4, first_image
    la s5, first_end
    call load_image
    addi s2, s2, 64
    li t0, 32768
    add s3, s3, t0
    la s4, second_image
    la s5, second_end
    call load_image
    fence.i
    ld ra, 248(sp)
    addi sp, sp, 256
    ret

load_image:
    sd ra, 240(sp)
    sub t0, s5, s4
    li t1, 176
    bltu t0, t1, invalid_image
    sd t0, 176(sp)
    # Copy only the fixed ELF header and two program headers before validation.
    li t0, 0
copy_header:
    add t2, s4, t0
    ld t3, 0(t2)
    add t2, sp, t0
    sd t3, 0(t2)
    addi t0, t0, 8
    bltu t0, t1, copy_header
    mv a0, sp
    li a1, 184
    addi a2, sp, 184
    li a3, 40
    li a4, 65536
    li a5, 16
    addi a6, sp, 224
    la a7, stack_bottom
    call syntrel_entry_stack_as_validate
    bnez a0, invalid_image
    ld t0, 184(sp)
    beqz t0, invalid_image
    sd t0, 0(s2)
    sd s3, 8(s2)
    mv a0, s3
    ld a1, 192(sp)
    ld a2, 200(sp)
    call copy_segment
    sd a0, 16(s2)
    li a0, 16384
    add a0, s3, a0
    sd a0, 24(s2)
    ld a1, 208(sp)
    ld a2, 216(sp)
    call copy_segment
    sd a0, 32(s2)
    ld ra, 240(sp)
    ret

# Only kernel-selected physical destinations are used. Pad the last page
# with zeroes, and leave all unused pages outside both PMP and Sv39.
copy_segment:
    add a1, s4, a1
    add a2, a0, a2
copy_next:
    lbu t0, 0(a1)
    sb t0, 0(a0)
    addi a0, a0, 1
    addi a1, a1, 1
    bltu a0, a2, copy_next
    li t0, 4095
    add t1, a0, t0
    not t0, t0
    and t1, t1, t0
pad_next:
    beq a0, t1, segment_done
    sb zero, 0(a0)
    addi a0, a0, 1
    j pad_next
segment_done:
    ret
invalid_image:
    li t0, 0xd3333
    j finish
.option pop
