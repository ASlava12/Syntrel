# Two separately linked, static user programs supplied by the build directory.
.set ELF_TASKS, 1
.equ CODE_VA, 0x80100000
.equ DATA_VA, 0x80110000
.equ RW_VA, 0x80120000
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
# One 64-byte record per slot: pc, RX/R/RW physical bounds and first RW PTE.
programs:
    .zero 128

.section .program_pool,"aw",@nobits
.balign 4096
program_pool:
    .zero 98304

.section .text.start,"ax"
.option push
.option norelax
load_programs:
    addi sp, sp, -352
    sd ra, 344(sp)
    la s2, programs
    la s3, program_pool
    la s4, first_image
    la s5, first_end
    call load_image
    addi s2, s2, 64
    li t0, 49152
    add s3, s3, t0
    la s4, second_image
    la s5, second_end
    call load_image
    fence.i
    ld ra, 344(sp)
    addi sp, sp, 352
    ret

load_image:
    sd ra, 336(sp)
    sub t0, s5, s4
    li t1, 176
    bltu t0, t1, invalid_image
    sd t0, 232(sp)
    li t2, 32768
    add t2, s3, t2
    sd t2, 240(sp)
    # Copy only complete headers. A missing third segment has a zero record.
    .irp offset,176,184,192,200,208,216,224
    sd zero, \offset(sp)
    .endr
    lhu t2, 56(s4)
    li t3, 3
    bne t2, t3, headers_ready
    li t1, 232
    bltu t0, t1, invalid_image
headers_ready:
    li t0, 0
copy_header:
    add t2, s4, t0
    ld t3, 0(t2)
    add t2, sp, t0
    sd t3, 0(t2)
    addi t0, t0, 8
    bltu t0, t1, copy_header
    mv a0, sp
    li a1, 248
    addi a2, sp, 248
    li a3, 72
    li a4, 65536
    li a5, 16
    addi a6, sp, 320
    la a7, stack_bottom
    call syntrel_entry_stack_as_validate
    bnez a0, invalid_image
    ld t0, 248(sp)
    beqz t0, invalid_image
    sd t0, 0(s2)
    sd s3, 8(s2)
    mv a0, s3
    ld a1, 256(sp)
    ld a2, 264(sp)
    mv a3, a2
    call copy_segment
    sd a0, 16(s2)
    li a0, 16384
    add a0, s3, a0
    sd a0, 24(s2)
    ld a1, 272(sp)
    ld a2, 280(sp)
    mv a3, a2
    call copy_segment
    sd a0, 32(s2)
    sd zero, 40(s2)
    sd zero, 48(s2)
    sd zero, 56(s2)
    ld a3, 304(sp)
    beqz a3, loaded
    ld t0, 312(sp)
    beqz t0, invalid_image
    sd t0, 56(s2)
    ld a0, 240(sp)
    sd a0, 40(s2)
    ld a1, 288(sp)
    ld a2, 296(sp)
    call copy_segment
    sd a0, 48(s2)
loaded:
    ld ra, 336(sp)
    ret

# Only kernel-selected physical destinations are used. Pad the last page
# with zeroes, and leave all unused pages outside both PMP and Sv39.
copy_segment:
    add a3, a0, a3              # memory end, including BSS
    beqz a2, clear_tail          # no file access for pure BSS
    add a1, s4, a1
    add a2, a0, a2
copy_next:
    lbu t0, 0(a1)
    sb t0, 0(a0)
    addi a0, a0, 1
    addi a1, a1, 1
    bltu a0, a2, copy_next
clear_tail:
    li t0, 4095
    add t1, a3, t0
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
