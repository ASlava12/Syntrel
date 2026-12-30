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
.include "queue.inc"

.section .bss
.balign 16
# One 64-byte record per slot: pc, RX/R/RW physical bounds and first RW PTE.
programs:
    .zero 128
consumed:
    .zero 8
active_processes:
    .zero 32                    # PID and timer switches for each slot
process_records:
    .zero 32 * IMAGE_COUNT      # outcome, slot, value, switches by PID - 1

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
    # Give the first occupants the same clean stacks as their successors.
    la t0, task_bounds
    ld a0, 0(t0)
    li a1, 65536
    call scrub
    la t0, task_bounds
    ld a0, 16(t0)
    li a1, 65536
    call scrub
    la s2, programs
    la s3, program_pool
    la s4, first_image
    la s5, first_end
    call load_image
    bnez a0, invalid_image
    addi s2, s2, 64
    li t0, 49152
    add s3, s3, t0
    la s4, second_image
    la s5, second_end
    call load_image
    bnez a0, invalid_image
    fence.i
    la t0, active_processes
    li t1, 1
    sd t1, 0(t0)
    li t1, 2
    sd t1, 16(t0)
    ld ra, 344(sp)
    addi sp, sp, 352
    ret

load_image:
    sd ra, 336(sp)
    sub t0, s5, s4
    li t1, 176
    bltu t0, t1, rejected_image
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
    bltu t0, t1, rejected_image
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
    beqz t0, rejected_image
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
    j loaded
rejected_image:
    li a0, 1
    ld ra, 336(sp)
    ret
loaded:
    li a0, 0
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

.section .text.start,"ax"
.option push
.option norelax
# All entries are from a U trap with interrupts masked. The peer lives in
# other_context. Use the bootstrap stack for loading and leave that frame alone.
retire_program:
    la sp, stack_top
    la s7, active_processes
    slli t0, s0, 4
    add s7, s7, t0
    ld a0, 0(s7)
    ld a3, 8(s7)
    call store_record
    sd zero, 0(s7)
    sd zero, 8(s7)
    addi sp, sp, -64
    sd s0, 0(sp)
    la t0, state
    ld t1, 8(t0)
    sd t1, 8(sp)
    la t0, consumed
    ld t1, 0(t0)
    sd t1, 16(sp)
    la t0, queue_count
    ld t1, 0(t0)
    sd t1, 24(sp)
    mv a0, sp
    li a1, 32
    addi a2, sp, 32
    li a3, 16
    li a4, 4096
    li a5, 16
    addi a6, sp, 48
    la a7, stack_bottom
    call syntrel_entry_stack_as_retire
    bnez a0, error
    ld t0, 32(sp)
    ld s6, 40(sp)
    addi sp, sp, 64
    li t1, 3
    bgtu t0, t1, timer_failed
    la t1, state
    sd t0, 8(t1)

    # Revoke access and invalidate cached translations before touching pages.
    csrw satp, zero
    csrw pmpcfg0, zero
    csrw pmpcfg2, zero
    sfence.vma
    csrr t0, satp
    csrr t1, pmpcfg0
    or t0, t0, t1
    csrr t1, pmpcfg2
    or t0, t0, t1
    bnez t0, protection_failed
    csrw mscratch, zero
    la t0, roots
    slli t1, s0, 3
    add t0, t0, t1
    sd zero, 0(t0)

    la a0, task_bounds
    slli t0, s0, 4
    add a0, a0, t0
    ld a0, 0(a0)
    li a1, 65536
    call scrub
    la a0, tables_base
    li a1, 12288
    mul t0, s0, a1
    add a0, a0, t0
    call scrub
    la s2, programs
    slli t0, s0, 6
    add s2, s2, t0
    mv a0, s2
    li a1, 64
    call scrub
    la s3, program_pool
    li a1, 49152
    mul t0, s0, a1
    add s3, s3, t0
    mv a0, s3
    call scrub
    la a0, trap_stack_top
    addi a0, a0, -272
    li a1, 272
    call scrub
slot_free:
    beqz s6, slot_idle
next_image:
    la t0, queue_count
    ld t0, 0(t0)
    bgtu s6, t0, timer_failed
    la t0, consumed
    sd s6, 0(t0)
    addi t0, s6, -1
    slli t0, t0, 4
    la t1, queue_entries
    add t0, t0, t1
    ld s4, 0(t0)
    ld s5, 8(t0)
    addi sp, sp, -352
    call load_image
    addi sp, sp, 352
    beqz a0, publish_image
    addi a0, s6, 2
    li a1, 3
    li a2, 13
    li a3, 0
    call store_record
    # Malformed queued images never reach the copy step. Keep the peer alive
    # and remember the rejection even if another queued image succeeds.
    la t0, failed_slots
    ld t1, 0(t0)
    li t2, 1
    sll t2, t2, s0
    or t1, t1, t2
    sd t1, 0(t0)
    la t0, queue_count
    ld t0, 0(t0)
    beq s6, t0, slot_idle
    addi s6, s6, 1
    j next_image

publish_image:
    fence.i
    call build_root
    addi t0, s6, 2
    sd t0, 0(s7)
    la t0, trap_stack_top
    addi t0, t0, -272
    ld t1, 0(s2)
    sd t1, 256(t0)
    sd s0, 64(t0)
    li t1, 128
    sd t1, 264(t0)
    li t1, USER_TOP
    csrw mscratch, t1
    la t0, state
    ld t1, 8(t0)
    li t2, 1
    sll t2, t2, s0
    or t1, t1, t2
    sd t1, 8(t0)
slot_idle:
    la t0, state
    ld t1, 8(t0)
    beqz t1, all_done
    la sp, trap_stack_top
    addi sp, sp, -272
    la a7, trap_stack_bottom
    call choose_task
    j resume_user

# a0 is a trusted slot base, a1 a nonzero multiple of eight.
scrub:
    add a1, a0, a1
scrub_word:
    sd zero, 0(a0)
    addi a0, a0, 8
    bltu a0, a1, scrub_word
    ret
.option pop

.option push
.option norelax
# a0 = one-based launch ID. Commit the outcome last, exactly once.
store_record:
    addi t0, a0, -1
    li t1, IMAGE_COUNT
    bgeu t0, t1, timer_failed
    slli t0, t0, 5
    la t1, process_records
    add t0, t0, t1
    ld t1, 0(t0)
    bnez t1, timer_failed
    sd s0, 8(t0)
    sd a2, 16(t0)
    sd a3, 24(t0)
    sd a1, 0(t0)
    ret

print_results:
    .if PRINT_RESULTS
    addi sp, sp, -80
    sd ra, 72(sp)
    li s2, 1
    la s3, process_records
report_next:
    sd s2, 0(sp)
    .irp offset,0,8,16,24
    ld t0, \offset(s3)
    sd t0, (8 + \offset)(sp)
    .endr
    mv a0, sp
    li a1, 40
    addi a2, sp, 40
    li a3, 1
    li a4, 1048576
    li a5, 16
    addi a6, sp, 48
    la a7, trap_stack_bottom
    call syntrel_entry_stack_as_process_row
    bnez a0, report_failed
    lbu t0, 40(sp)
    beqz t0, report_failed
    addi s3, s3, 32
    addi s2, s2, 1
    li t0, IMAGE_COUNT
    bleu s2, t0, report_next
    ld ra, 72(sp)
    addi sp, sp, 80
    .endif
    ret
.option pop
