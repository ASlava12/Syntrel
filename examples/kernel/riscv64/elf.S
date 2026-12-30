# Static user programs supplied by the build directory.
.set ELF_TASKS, 1
.equ CODE_VA, 0x80100000
.equ DATA_VA, 0x80110000
.equ RW_VA, 0x80120000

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
.if SLOT_COUNT < 2 || SLOT_COUNT > 8
.error "invalid process slot count"
.endif
.include "tasks.S"

.section .bss
.balign 16
# One 64-byte record per slot: pc, RX/R/RW physical bounds and first RW PTE.
programs:
    .zero SLOT_COUNT * 64
extents:
    .zero 8 * 16                # ELF ranges by slot, zero pairs are empty
    .zero 8 * 16                # stack and Sv39 ranges at offset 128
last_pid:
    .zero 8
active_processes:
    .zero SLOT_COUNT * 16       # PID and timer switches for each slot
process_records:
    .zero 32 * IMAGE_COUNT      # outcome, slot, value, switches by PID - 1

.section .program_pool,"aw",@nobits
.balign 4096
program_pool:
    .zero (62 + (SLOT_COUNT - 2) * 22) * 4096
program_limit:

.section .text.start,"ax"
.option push
.option norelax
load_programs:
    li s6, 1
    li s10, 0
    j dispatch_next

load_image:
    sd ra, 632(sp)
    sub t0, s5, s4
    li t1, 176
    bltu t0, t1, rejected_image
    sd t0, 232(sp)
    la t3, program_pool
    la t4, program_limit
    sd t3, 240(sp)
    sd t4, 248(sp)
    li t3, SLOT_COUNT - 1
    sub t3, t3, s0
    seqz t3, t3                 # keep the final slot against the high edge
    sd t3, 256(sp)
    la t2, extents
    addi t3, sp, 264
    addi t4, t2, 256
copy_extents:
    ld t5, 0(t2)
    sd t5, 0(t3)
    addi t2, t2, 8
    addi t3, t3, 8
    bltu t2, t4, copy_extents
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
    li a1, 520
    addi a2, sp, 520
    li a3, 96
    li a4, 65536
    li a5, 16
    addi a6, sp, 616
    la a7, stack_bottom
    call syntrel_entry_stack_as_validate
    bnez a0, invalid_image
    ld t0, 520(sp)
    beqz t0, plan_rejected
    ld s3, 592(sp)
    ld s9, 600(sp)
    ld s11, 608(sp)
    li t1, 19 * 4096
    add s8, s11, t1
    li a0, -1
    call check_ranges
    ld t0, 520(sp)
    sd t0, 0(s2)
    sd s3, 8(s2)
    mv a0, s3
    ld a1, 528(sp)
    ld a2, 536(sp)
    mv a3, a2
    call copy_segment
    sd a0, 16(s2)
    sd a0, 24(s2)
    ld a1, 544(sp)
    ld a2, 552(sp)
    mv a3, a2
    call copy_segment
    sd a0, 32(s2)
    sd zero, 40(s2)
    sd zero, 48(s2)
    sd zero, 56(s2)
    ld a3, 576(sp)
    beqz a3, loaded
    ld t0, 584(sp)
    beqz t0, invalid_image
    sd t0, 56(s2)
    sd a0, 40(s2)
    ld a1, 560(sp)
    ld a2, 568(sp)
    call copy_segment
    sd a0, 48(s2)
loaded:
    bne a0, s9, allocation_failed
    mv a0, s11
    li a1, 19 * 4096
    call scrub
    la t0, task_bounds
    slli t1, s0, 4
    add t0, t0, t1
    sd s11, 0(t0)
    li t1, 65536
    add t1, t1, s11
    sd t1, 8(t0)
    la t0, extents
    slli t1, s0, 4
    add t0, t0, t1
    sd s3, 0(t0)
    sd s9, 8(t0)
    sd s11, 128(t0)
    sd s8, 136(t0)
    li a0, 0
    ld ra, 632(sp)
    ret

plan_rejected:
    ld a0, 528(sp)
    ld ra, 632(sp)
    ret
rejected_image:
    li a0, 13
    ld ra, 632(sp)
    ret
boot_rejected:
    li t0, 14
    bne a0, t0, invalid_image
    li t0, 0xe3333
    j finish

# Validate both ranges before the first copy or scrub. During retirement
# a0 is the byte offset of the retiring owner, otherwise no record is skipped.
# [s3,s9) holds the ELF, [s11,s8) holds the stack and three page tables.
check_ranges:
    la t1, program_pool
    la t2, program_limit
    or t3, s3, s9
    or t3, t3, s11
    or t3, t3, s8
    li t4, 4095
    and t3, t3, t4
    bnez t3, allocation_failed
    bltu s3, t1, allocation_failed
    bgtu s9, t2, allocation_failed
    bgeu s3, s9, allocation_failed
    bltu s11, t1, allocation_failed
    bgtu s8, t2, allocation_failed
    bgeu s11, s8, allocation_failed
    sub t3, s8, s11
    li t4, 19 * 4096
    bne t3, t4, allocation_failed
    bgeu s3, s8, ranges_disjoint
    bltu s11, s9, allocation_failed
ranges_disjoint:
    la t1, extents
    li t2, 0
check_owner:
    andi t3, t2, 127
    beq t3, a0, next_owner
    ld t3, 0(t1)
    ld t4, 8(t1)
    bgeu s3, t4, check_stack
    bltu t3, s9, allocation_failed
check_stack:
    bgeu s11, t4, next_owner
    bltu t3, s8, allocation_failed
next_owner:
    addi t1, t1, 16
    addi t2, t2, 16
    li t3, 256
    bltu t2, t3, check_owner
    ret

# Only kernel-selected physical destinations are used. Pad the last page
# with zeroes, and leave all unused pages outside both PMP and Sv39.
copy_segment:
    sub t0, s9, a0
    bgtu a3, t0, allocation_failed
    bgtu a2, a3, allocation_failed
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
# U traps arrive with interrupts masked. Load on the bootstrap stack and
# leave the saved frames of all remaining processes alone.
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
    li a0, 1
    call dispatch_event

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

    la s2, programs
    slli t0, s0, 6
    add s2, s2, t0
    # Reclaim only the retiring slot, including an interior allocation.
    la t0, extents
    slli t1, s0, 4
    add t0, t0, t1
    ld s3, 0(t0)
    ld s9, 8(t0)
    ld s11, 128(t0)
    ld s8, 136(t0)
    mv a0, t1
    call check_ranges
check_extent:
    ld t1, 8(s2)
    bne t1, s3, allocation_failed
    ld t1, 48(s2)
    bnez t1, check_end
    ld t1, 32(s2)
check_end:
    bne t1, s9, allocation_failed
    la t0, task_bounds
    slli t2, s0, 4
    add t0, t0, t2
    ld t2, 0(t0)
    bne s11, t2, allocation_failed
    li t3, 65536
    add t2, t2, t3
    ld t3, 8(t0)
    bne t2, t3, allocation_failed
    li t3, 12288
    add t2, t2, t3
    bne t2, s8, allocation_failed
    sd zero, 0(t0)
    sd zero, 8(t0)
    mv a0, s3
    sub a1, s9, s3
    call scrub
    mv a0, s11
    sub a1, s8, s11
    call scrub
    mv a0, s2
    li a1, 64
    call scrub
    la t0, extents
    slli t1, s0, 4
    add t0, t0, t1
    sd zero, 0(t0)
    sd zero, 8(t0)
    sd zero, 128(t0)
    sd zero, 136(t0)
    la a0, trap_stack_top
    addi a0, a0, -FRAME_BYTES
    li a1, FRAME_BYTES
    call scrub
slot_free:
dispatch_next:
    beqz s6, slot_idle
    mv s0, s10
    la s7, active_processes
    slli t0, s0, 4
    add s7, s7, t0
    ld t0, 0(s7)
    bnez t0, timer_failed
    la s2, programs
    slli t0, s0, 6
    add s2, s2, t0
    addi t0, s6, -1
    li t1, IMAGE_COUNT
    bgeu t0, t1, timer_failed
    slli t0, t0, 4
    la t1, queue_entries
    add t0, t0, t1
    ld s4, 0(t0)
    ld s5, 8(t0)
    addi sp, sp, -640
    call load_image
    addi sp, sp, 640
    beqz a0, publish_image
    li t0, 16
    beq a0, t0, allocation_failed
    li t0, 15
    beq a0, t0, handle_load_status
    li t0, 2
    bleu s6, t0, boot_rejected
handle_load_status:
    call dispatch_event
    li t0, 15
    beq a0, t0, dispatch_next
    mv a2, a0
    la t0, last_pid
    ld a0, 0(t0)
    li a1, 3
    li a3, 0
    call store_record
    # Rejected queued images never reach the copy step. Keep the peer alive
    # and remember the rejection even if another queued image succeeds.
    la t0, failed_slots
    ld t1, 0(t0)
    li t2, 1
    sll t2, t2, s0
    or t1, t1, t2
    sd t1, 0(t0)
    j dispatch_next

publish_image:
    fence.i
    call build_root
    sd s6, 0(s7)
    call init_context
    li a0, 0
    call dispatch_event
    j dispatch_next

# Preserve event in a0 and retiring slot in s0 through cleanup.
# The next slot (s10) and PID (s6) are used only after cleanup completes.
dispatch_event:
    addi sp, sp, -96
    sd ra, 88(sp)
    sd s0, 0(sp)
    la t0, state
    ld t1, 8(t0)
    sd t1, 8(sp)
    la t0, last_pid
    ld t1, 0(t0)
    sd t1, 16(sp)
    li t1, IMAGE_COUNT
    sd t1, 24(sp)
    sd a0, 32(sp)
    li t1, SLOT_COUNT
    sd t1, 40(sp)
    mv a0, sp
    li a1, 48
    addi a2, sp, 48
    li a3, 32
    li a4, 4096
    li a5, 16
    addi a6, sp, 80
    la a7, stack_bottom
    call syntrel_entry_stack_as_dispatch
    bnez a0, error
    ld a0, 32(sp)
    ld t0, 48(sp)
    ld t1, 56(sp)
    ld s10, 64(sp)
    ld s6, 72(sp)
    ld ra, 88(sp)
    addi sp, sp, 96
    li t2, (1 << SLOT_COUNT) - 1
    bgtu t0, t2, timer_failed
    li t2, SLOT_COUNT - 1
    bgtu s10, t2, timer_failed
    la t2, state
    sd t0, 8(t2)
    la t2, last_pid
    sd t1, 0(t2)
    ret

slot_idle:
    la t0, state
    ld t1, 8(t0)
    beqz t1, all_done
    ld t2, 16(t0)
    beqz t2, start_ready
    j select_after_exit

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
