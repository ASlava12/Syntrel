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
.equ EXTENT_BYTES, 80
.ifdef SMP_ELF
.equ HARTS, SLOT_COUNT
.set ISOLATED, 1
.include "parallel_timer.S"
.endif
.include "tasks.S"

.section .bss
.balign 16
# One 64-byte record per slot: pc, RX/R/RW physical bounds and first RW PTE.
programs:
    .zero SLOT_COUNT * 64
extents:
    .zero 8 * EXTENT_BYTES      # per slot: RX, R, optional RW, stack, tables
extents_end:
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
.ifndef SMP_ELF
load_programs:
    li s6, 1
    li s10, 0
    j dispatch_next

.endif
load_image:
    sd ra, 1024(sp)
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
    la t4, extents_end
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
    li a1, 904
    addi a2, sp, 904
    li a3, 112
    li a4, 524288
    li a5, 16
    addi a6, sp, 1016
    la a7, stack_bottom
    call syntrel_entry_stack_as_validate
    bnez a0, invalid_image
    ld t0, 904(sp)
    beqz t0, plan_rejected
    la s1, extents
    li t1, EXTENT_BYTES
    mul t1, s0, t1
    add s1, s1, t1
    # Stage all five ranges while interrupts are masked. No user-memory
    # writes until the entire plan passes the overlap and alignment checks.
    ld a0, 976(sp)
    ld a1, 920(sp)
    mv a2, s1
    call segment_extent
    ld a0, 984(sp)
    ld a1, 936(sp)
    addi a2, s1, 16
    call segment_extent
    ld a0, 992(sp)
    ld a1, 960(sp)
    beqz a1, no_data_extent
    ld t0, 968(sp)
    beqz t0, allocation_failed
    addi a2, s1, 32
    call segment_extent
    j stack_extent
no_data_extent:
    ld t0, 968(sp)
    or t0, t0, a0
    bnez t0, allocation_failed
    sd zero, 32(s1)
    sd zero, 40(s1)
stack_extent:
    ld s11, 1000(sp)
    li t1, 16 * 4096
    add t1, s11, t1
    sd s11, 48(s1)
    sd t1, 56(s1)
    ld t0, 1008(sp)
    li t1, 3 * 4096
    add s8, t0, t1
    sd t0, 64(s1)
    sd s8, 72(s1)
    call check_ranges
    ld t0, 904(sp)
    sd t0, 0(s2)
    ld t0, 968(sp)
    sd t0, 56(s2)
    .irp offset,0,8,16,24,32,40
    ld t0, \offset(s1)
    sd t0, (8 + \offset)(s2)
    .endr
    ld a0, 0(s1)
    ld s9, 8(s1)
    ld a1, 912(sp)
    ld a2, 920(sp)
    mv a3, a2
    call copy_segment
    ld a0, 16(s1)
    ld s9, 24(s1)
    ld a1, 928(sp)
    ld a2, 936(sp)
    mv a3, a2
    call copy_segment
    ld a3, 960(sp)
    beqz a3, loaded
    ld a0, 32(s1)
    ld s9, 40(s1)
    ld a1, 944(sp)
    ld a2, 952(sp)
    call copy_segment
loaded:
    mv a0, s11
    li a1, 16 * 4096
    call scrub
    ld a0, 64(s1)
    li a1, 3 * 4096
    call scrub
    la t0, task_bounds
    slli t1, s0, 4
    add t0, t0, t1
    sd s11, 0(t0)
    li t1, 65536
    add t1, t1, s11
    sd t1, 8(t0)
    li a0, 0
    ld ra, 1024(sp)
    ret

plan_rejected:
    ld a0, 912(sp)
    ld ra, 1024(sp)
    ret
rejected_image:
    li a0, 13
    ld ra, 1024(sp)
    ret
boot_rejected:
    li t0, 14
    bne a0, t0, invalid_image
    li t0, 0xe3333
    j finish

# Bound the segment length before rounding to full pages.
segment_extent:
    beqz a1, allocation_failed
    li t0, 65536
    bgtu a1, t0, allocation_failed
    li t0, 4095
    add a1, a1, t0
    not t0, t0
    and a1, a1, t0
    add a1, a1, a0
    sd a0, 0(a2)
    sd a1, 8(a2)
    ret

# Compare each nonempty range with every other range, including siblings
# of this slot. Only RW may be absent. Repeat before scrubbing on release.
check_ranges:
    mv a0, s1
    addi a1, s1, EXTENT_BYTES
    la a2, program_pool
    la a3, program_limit
check_range:
    ld t0, 0(a0)
    ld t1, 8(a0)
    addi t2, s1, 32
    bne a0, t2, check_bounds
    or t2, t0, t1
    beqz t2, range_checked
check_bounds:
    bltu t0, a2, allocation_failed
    bgtu t1, a3, allocation_failed
    bgeu t0, t1, allocation_failed
    or t2, t0, t1
    li t3, 4095
    and t2, t2, t3
    bnez t2, allocation_failed
    la t2, extents
    la t3, extents_end
check_owner:
    beq a0, t2, next_owner
    ld t4, 8(t2)
    bgeu t0, t4, next_owner
    ld t4, 0(t2)
    bltu t4, t1, allocation_failed
next_owner:
    addi t2, t2, 16
    bltu t2, t3, check_owner
range_checked:
    addi a0, a0, 16
    bltu a0, a1, check_range
    ld t0, 48(s1)
    ld t1, 56(s1)
    sub t1, t1, t0
    li t0, 16 * 4096
    bne t1, t0, allocation_failed
    ld t0, 64(s1)
    ld t1, 72(s1)
    sub t1, t1, t0
    li t0, 3 * 4096
    bne t1, t0, allocation_failed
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
    bne a0, s9, allocation_failed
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
.ifndef SMP_ELF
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
.else
# The retiring hart holds the allocator lock. Other slots may be running.
release_slot:
    addi sp, sp, -16
    sd ra, 0(sp)
.endif
    la t0, roots
    slli t1, s0, 3
    add t0, t0, t1
    ld s9, 0(t0)
    sd zero, 0(t0)

    la s2, programs
    slli t0, s0, 6
    add s2, s2, t0
    la s1, extents
    li t0, EXTENT_BYTES
    mul t0, s0, t0
    add s1, s1, t0
    call check_ranges
    # Match the saved satp to the recorded root before scrubbing tables.
    ld t0, 64(s1)
    srli t0, t0, 12
    li t1, 0x8000000000000000
    or t0, t0, t1
    bne t0, s9, allocation_failed
    .irp offset,0,8,16,24,32,40
    ld t0, \offset(s1)
    ld t1, (8 + \offset)(s2)
    bne t0, t1, allocation_failed
    .endr
    la t0, task_bounds
    slli t2, s0, 4
    add t0, t0, t2
    ld t2, 0(t0)
    ld t1, 48(s1)
    bne t1, t2, allocation_failed
    li t3, 65536
    add t2, t2, t3
    ld t3, 8(t0)
    bne t2, t3, allocation_failed
    sd zero, 0(t0)
    sd zero, 8(t0)
    mv s3, s1
    addi s8, s1, EXTENT_BYTES
release_range:
    ld a0, 0(s3)
    ld a1, 8(s3)
    beqz a1, released_range
    sub a1, a1, a0
    call scrub
released_range:
    addi s3, s3, 16
    bltu s3, s8, release_range
    mv a0, s2
    li a1, 64
    call scrub
    mv a0, s1
    li a1, EXTENT_BYTES
    call scrub
    .ifdef SMP_ELF
    ld ra, 0(sp)
    addi sp, sp, 16
    ret
    .else
    la a0, trap_stack_top
    addi a0, a0, -FRAME_BYTES
    li a1, FRAME_BYTES
    call scrub
slot_free:
    .endif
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
    addi sp, sp, -1040
    call load_image
    addi sp, sp, 1040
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
    .ifndef SMP_ELF
    # Rejected queued images never reach the copy step. Keep the peer alive
    # and remember the rejection even if another queued image succeeds.
    la t0, failed_slots
    ld t1, 0(t0)
    li t2, 1
    sll t2, t2, s0
    or t1, t1, t2
    sd t1, 0(t0)
    .endif
    j dispatch_next

publish_image:
    fence.i
    call build_root
    sd s6, 0(s7)
    .ifndef SMP_ELF
    call init_context
    .endif
    li a0, 0
    call dispatch_event
    .ifdef SMP_ELF
    # Publish only after validation, mapping and the ready-mask update.
    # The target hart executes fence.i after acquiring this fresh PID.
    addi sp, sp, -64
    sd s0, 0(sp)
    li t0, HARTS
    sd t0, 8(sp)
    ld t0, 0(s7)
    sd t0, 16(sp)
    li t0, IMAGE_COUNT
    sd t0, 24(sp)
    csrr t0, mhartid
    sd t0, 32(sp)
    mv a0, sp
    li a1, 40
    addi a2, sp, 40
    li a3, 1
    li a4, 65536
    li a5, 32
    addi a6, sp, 48
    la a7, stack_bottom
    call syntrel_entry_stack_as_publish_job
    bnez a0, error
    lbu t0, 40(sp)
    beqz t0, invalid_job
    addi sp, sp, 64
    .endif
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

    .ifndef SMP_ELF
slot_idle:
    la t0, state
    ld t1, 8(t0)
    beqz t1, all_done
    ld t2, 16(t0)
    beqz t2, start_ready
    j select_after_exit

    .endif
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
    addi a6, sp, 48
    .ifdef SMP_ELF
    la a7, stack_bottom
    .else
    la a7, trap_stack_bottom
    .endif
    li a4, 1048576
    li a5, 16
    call syntrel_entry_stack_as_process_row
    bnez a0, report_failed
    lbu t0, 40(sp)
    beqz t0, report_failed
    .ifdef SMP_ELF
    li t1, 1
    beq t0, t1, 1f
    la t1, queue_failed
    sd t0, 0(t1)
1:
    .endif
    addi s3, s3, 32
    addi s2, s2, 1
    li t0, IMAGE_COUNT
    bleu s2, t0, report_next
    ld ra, 72(sp)
    addi sp, sp, 80
    .endif
    ret
.option pop
