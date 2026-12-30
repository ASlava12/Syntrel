# Alternative bootstrap sharing the fault vector, trap stack and mret with start.S.
.ifndef ELF_TASKS
.equ SLOT_COUNT, 2
.equ STDIN_PID, 1
.endif
.set MULTITASK, 1
.ifndef SMP_ELF
.include "start.S"
.endif

    .ifndef ELF_TASKS
.section .task_pool,"aw",@nobits
.balign 4096
pool_base:
    .zero 33 * 4096
pool_limit:
    .endif

# Both tasks use the same virtual stack and unmapped adjacent pages.
.equ USER_BOTTOM, 0x801e0000
.equ USER_TOP, 0x801f0000
.if USER_TOP - USER_BOTTOM != 65536
.error "write_source requires a 64 KiB stack window"
.endif
    .ifndef ELF_TASKS
.section .tables,"aw",@nobits
.balign 4096
tables_base:
    .zero 6 * 4096
tables_end:
    .endif

# The fifth extent records the trusted Sv39 root independently of x2.
.macro root_address dst, slot, tmp
    .ifdef ELF_TASKS
    la \dst, extents
    li \tmp, EXTENT_BYTES
    mul \tmp, \slot, \tmp
    add \dst, \dst, \tmp
    ld \dst, 64(\dst)
    .else
    la \dst, tables_base
    li \tmp, 12288
    mul \tmp, \tmp, \slot
    add \dst, \dst, \tmp
    .endif
.endm

.section .bss
.balign 16
roots:
    .zero SLOT_COUNT * 8
.balign 16
task_bounds:
    .zero SLOT_COUNT * 16
.ifndef SMP_ELF
contexts:
    .zero SLOT_COUNT * FRAME_BYTES
contexts_end:
state:
    .zero 24                    # current, ready mask, absolute deadline
results:
    .zero SLOT_COUNT * 8
preemptions:
    .zero SLOT_COUNT * 8
    .ifdef ELF_TASKS
    .if SLOT_COUNT < 8
    .zero (8 - SLOT_COUNT) * 16
    .endif
summary_slots:
    .zero 8
    .endif
failed_slots:
    .zero 8

.endif
.section .text.start,"ax"
.option push
.option norelax
.ifndef SMP_ELF
tasks_start:
    .ifdef ELF_TASKS
    j load_programs
    .else
    # Run the allocator on the bootstrap stack before enabling interrupts.
    addi sp, sp, -32
    la t0, pool_base
    la t1, pool_limit
    sd t0, 0(sp)
    sd t1, 8(sp)
    mv a0, sp
    li a1, 16
    la a2, task_bounds
    li a3, 32
    li a4, 65536
    li a5, 16
    addi a6, sp, 16
    la a7, stack_bottom
    call syntrel_entry_stack_as_stacks
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, allocation_failed
    # Validate the packed result before installing either stack pointer.
    la t0, task_bounds
    ld t1, 0(t0)
    ld t2, 8(t0)
    ld t3, 16(t0)
    ld t4, 24(t0)
    la t5, pool_base
    bltu t1, t5, allocation_failed
    la t5, pool_limit
    bgtu t4, t5, allocation_failed
    bgeu t1, t2, allocation_failed
    bgeu t2, t3, allocation_failed
    bgeu t3, t4, allocation_failed
    or t5, t1, t3
    li t6, 4095
    and t5, t5, t6
    bnez t5, allocation_failed
    li t6, 65536
    sub t5, t2, t1
    bne t5, t6, allocation_failed
    sub t5, t4, t3
    bne t5, t6, allocation_failed
    addi sp, sp, 32

    # Build immutable Sv39 tables on the bootstrap stack before the first mret.
    la t0, tables_base
    la t1, tables_end
clear_tables:
    sd zero, 0(t0)
    addi t0, t0, 8
    bltu t0, t1, clear_tables
    li s0, 0
    call build_root
    li s0, 1
    call build_root
    j roots_ready
    .endif

.endif
.include "sv39.inc"

# Build one slot on the bootstrap stack, leaving the other root intact.
build_root:
    addi sp, sp, -96
    sd ra, 88(sp)
    root_address s1, s0, t0
    sd s1, 0(sp)
    .ifdef ELF_TASKS
    la s2, programs
    slli t0, s0, 6
    add s2, s2, t0
    ld t0, 8(s2)
    sd t0, 8(sp)
    ld t0, 24(s2)
    .else
    la t0, user_begin
    sd t0, 8(sp)
    la t0, user_data_begin
    .endif
    sd t0, 16(sp)
    la t0, task_bounds
    slli t1, s0, 4
    add t0, t0, t1
    ld t0, 0(t0)
    sd t0, 24(sp)
    la a7, stack_bottom
    prepare_descriptors
    la t0, roots
    slli t1, s0, 3
    add t0, t0, t1
    ld t1, 32(sp)
    sd t1, 0(t0)
    .ifdef ELF_TASKS
    li a0, CODE_VA
    ld a1, 16(s2)
    ld t0, 8(s2)
    sub a1, a1, t0
    add a1, a1, a0
    .else
    la a0, user_begin
    la a1, user_end
    .endif
    ld a2, 56(sp)
    call map_pages
    .ifdef ELF_TASKS
    li a0, DATA_VA
    ld a1, 32(s2)
    ld t0, 24(s2)
    sub a1, a1, t0
    add a1, a1, a0
    .else
    la a0, user_data_begin
    la a1, user_data_end
    .endif
    ld a2, 64(sp)
    call map_pages
    .ifdef ELF_TASKS
    ld a2, 56(s2)
    beqz a2, map_stack
    li a0, RW_VA
    ld a1, 48(s2)
    ld t0, 40(s2)
    sub a1, a1, t0
    add a1, a1, a0
    call map_pages
map_stack:
    .endif
    li a0, USER_BOTTOM
    li a1, USER_TOP
    ld a2, 72(sp)
    call map_pages
    ld ra, 88(sp)
    addi sp, sp, 96
    ret
.ifndef SMP_ELF
    .ifndef ELF_TASKS
roots_ready:
    li s0, 0
    call init_context
    li s0, 1
    call init_context
    la t0, state
    li t1, 3
    sd t1, 8(t0)
    .endif
start_ready:
    la a7, stack_bottom
    call choose_task
    li t0, 128
    csrw mie, t0
    j restore_selected

# Return the address of a trusted slot in t0. Never use user x8 as an index.
context_address:
    li t0, SLOT_COUNT - 1
    bgtu s0, t0, timer_failed
    li t0, FRAME_BYTES
    mul t0, t0, s0
    la t1, contexts
    add t0, t0, t1
    ret

# Both initial and replacement processes start in a zeroed slot.
init_context:
    mv t6, ra
    call context_address
    li t1, USER_TOP
    sd t1, 16(t0)
    .ifdef ELF_TASKS
    la t1, programs
    slli t2, s0, 6
    add t1, t1, t2
    ld t1, 0(t1)
    .else
    la t1, task_start
    .endif
    sd t1, 256(t0)
    sd s0, 64(t0)
    li t1, 128
    sd t1, 264(t0)               # MPP = U, MPIE = 1
    jr t6

    .ifndef ELF_TASKS
.section .user.entry,"ax"
task_start:
    li s1, 65536
    sub s1, sp, s1
    addi sp, sp, -32
    li t0, 17
    li t1, 2000003
    beqz s0, run_task
    li t0, 93
    li t1, 3000007
run_task:
    sd t0, 0(sp)
    sd t1, 8(sp)
    mv a0, sp
    li a1, 16
    addi a2, sp, 16
    li a3, 8
    li a4, 80000000
    li a5, 16
    addi a6, sp, 24
    mv a7, s1
    call syntrel_entry_stack_as_work
    ld a1, 16(sp)
    li a7, 1
    ecall
    unimp
    .endif

.section .text.start,"ax"
.endif
# PMP also grants read-only access for the current hardware page walker.
install_access:
    .ifdef SMP_ELF
    csrr t0, mhartid
    .else
    ld t0, 264(sp)
    li t1, 0x1800
    and t0, t0, t1
    bnez t0, protection_failed
    li t0, 128
    sd t0, 264(sp)
    la t0, state
    ld t0, 0(t0)
    .endif
    slli t0, t0, 4
    la t1, task_bounds
    add t1, t1, t0
    ld t2, 0(t1)
    ld t3, 8(t1)
    .ifdef ELF_TASKS
    # t0 is still the task index multiplied by 16.
    slli t0, t0, 2
    la t1, programs
    add t1, t1, t0
    ld a6, 40(t1)
    ld a7, 48(t1)
    ld t4, 24(t1)
    ld t5, 32(t1)
    ld t0, 8(t1)
    ld t1, 16(t1)
    .else
    la t0, user_begin
    la t1, user_end
    la t4, user_data_begin
    la t5, user_data_end
    .endif
    srli t0, t0, 2
    srli t1, t1, 2
    srli t2, t2, 2
    srli t3, t3, 2
    csrw pmpcfg2, zero           # virt reset profile has 16 PMP entries
    csrr a0, pmpcfg2
    bnez a0, protection_failed
    .ifdef ELF_TASKS
    beqz a7, no_rw
    srli a6, a6, 2
    srli a7, a7, 2
    csrw pmpaddr8, a6
    csrw pmpaddr9, a7
    li a0, 0x0b00               # entry 9 TOR RW, never executable
    csrw pmpcfg2, a0
    csrr a1, pmpcfg2
    bne a1, a0, protection_failed
    csrr a0, pmpaddr8
    bne a0, a6, protection_failed
    csrr a0, pmpaddr9
    bne a0, a7, protection_failed
no_rw:
    .endif
    csrw pmpcfg0, zero
    csrw pmpaddr0, t0
    csrw pmpaddr1, t1
    csrw pmpaddr2, t2
    csrw pmpaddr3, t3
    srli t4, t4, 2
    srli t5, t5, 2
    csrw pmpaddr4, t4
    csrw pmpaddr5, t5
    .ifdef SMP_ELF
    csrr a1, mhartid
    .else
    la a1, state
    ld a1, 0(a1)
    .endif
    li a2, 12288
    root_address a4, a1, a3
    add a5, a4, a2
    srli a4, a4, 2
    srli a5, a5, 2
    csrw pmpaddr6, a4
    csrw pmpaddr7, a5
    li t6, 0x090009000b000d00
    csrw pmpcfg0, t6
    csrr a0, pmpcfg0
    bne a0, t6, protection_failed
    .irp n,0,1,2,3,4,5
    csrr a0, pmpaddr\n
    bne a0, t\n, protection_failed
    .endr
    csrr a0, pmpaddr6
    bne a0, a4, protection_failed
    csrr a0, pmpaddr7
    bne a0, a5, protection_failed
    la a0, roots
    slli a1, a1, 3
    add a0, a0, a1
    ld a0, 0(a0)
    li a2, 8
    slli a2, a2, 60
    srli a4, a4, 10
    or a2, a2, a4
    bne a0, a2, protection_failed
    csrw satp, a0
    csrr a1, satp
    bne a1, a0, protection_failed
    sfence.vma
    ret
protection_failed:
    li t0, 0xc3333
    j finish

.ifndef SMP_ELF
user_trap:
    csrr t0, mcause
    li t1, 8
    bne t0, t1, check_timer
    li t1, 2
    beq a7, t1, user_write
    li t1, 5
    beq a7, t1, task_identity
    li t1, 4
    beq a7, t1, task_identity
    li t1, 3
    bne a7, t1, complete_task
task_identity:
    # getpid uses only trusted scheduler state, never a user-supplied slot.
    la t0, state
    ld t0, 0(t0)
    .ifdef ELF_TASKS
    slli t0, t0, 4
    la t1, active_processes
    add t0, t0, t1
    ld t0, 0(t0)
    beqz t0, timer_failed
    .else
    addi t0, t0, 1
    .endif
    li t1, 3
    bne a7, t1, user_read
    j syscall_return
check_timer:
    li t1, 0x8000000000000007
    bne t0, t1, complete_task
    # Reject an invalid outgoing stack before it can poison the ready queue.
    csrr t2, mscratch
    li t3, USER_BOTTOM
    li t4, USER_TOP
    andi t5, t2, 15
    bnez t5, complete_task
    addi t3, t3, 32
    bltu t2, t3, complete_task
    bgtu t2, t4, complete_task
    j timer_select

.endif
.macro console_floor
    .ifdef SMP_ELF
    csrr a7, mhartid
    slli a7, a7, STACK_SHIFT
    la t6, irq_stacks
    add a7, a7, t6
    addi a7, a7, 32
    .else
    la a7, trap_stack_bottom
    .endif
.endm
# ecall 4 (single) and 5 (batch). Only the requested length comes from
# saved user a0. The PID in t0 and the configured owner are trusted.
user_read:
    addi sp, sp, -64
    sd ra, 48(sp)
    sd t0, 0(sp)
    li t1, STDIN_PID
    sd t1, 8(sp)
    sd a7, 16(sp)
    ld t1, 144(sp)              # saved a0 at 80 + 64
    sd t1, 24(sp)
    mv a0, sp
    li a1, 32
    addi a2, sp, 32
    li a3, 8
    li a4, 4096
    li a5, 16
    addi a6, sp, 40
    console_floor
    call syntrel_entry_stack_as_console_input
    bnez a0, error
    ld t0, 32(sp)
    ld ra, 48(sp)
    addi sp, sp, 64
    j syscall_return

# ecall 2: write(a0=buffer, a1=count) -> a0=bytes written.
# Ten input words, two result words, step count and saved return address.
user_write:
    addi sp, sp, -112
    sd ra, 104(sp)
    .ifdef SMP_ELF
    csrr t1, mhartid
    .else
    la t1, state
    ld t1, 0(t1)
    .endif
    la t2, task_bounds
    slli t3, t1, 4
    add t2, t2, t3
    ld t4, 0(t2)
    li t3, USER_BOTTOM
    sd t3, 0(sp)
    sd t4, 8(sp)
    sd a0, 16(sp)
    sd a1, 24(sp)
    # Untrusted addresses only select bounded slots in the trusted leaf.
    # A request of at most 64 bytes spans at most two pages.
    root_address t2, t1, t3
    # Snapshot satp and both parent entries for the fixed 2 MiB window.
    # Addresses come from root_address, never from unverified table words.
    sd t2, 48(sp)
    csrr t3, satp
    sd t3, 56(sp)
    ld t3, 16(t2)
    sd t3, 64(sp)
    li t4, 4096
    add t2, t2, t4
    ld t3, 0(t2)
    sd t3, 72(sp)
    add t2, t2, t4
    add t4, a0, a1
    addi t4, t4, -1
    srli t3, a0, 12
    srli t4, t4, 12
    andi t3, t3, 511
    andi t4, t4, 511
    slli t3, t3, 3
    slli t4, t4, 3
    add t3, t3, t2
    add t4, t4, t2
    ld t3, 0(t3)
    ld t4, 0(t4)
    sd t3, 32(sp)
    sd t4, 40(sp)
    mv a0, sp
    li a1, 80
    addi a2, sp, 80
    li a3, 16
    li a4, 4096
    li a5, 16
    addi a6, sp, 96
    console_floor
    call syntrel_entry_stack_as_write_source
    bnez a0, error
    ld t0, 80(sp)
    li t1, 1
    bne t0, t1, protection_failed
    ld t0, 88(sp)
    beqz t0, write_return
    mv t1, t0
    ld t0, 24(sp)
    sd t0, 64(sp)
    li t2, 64
    bgtu t0, t2, error
    mv t2, sp
    addi t3, sp, 64
zero_buffer:
    sd zero, 0(t2)
    addi t2, t2, 8
    bltu t2, t3, zero_buffer
    mv t2, sp
    add t3, t2, t0
copy_buffer:
    lbu t4, 0(t1)
    sb t4, 0(t2)
    addi t1, t1, 1
    addi t2, t2, 1
    bltu t2, t3, copy_buffer
    mv a0, sp
    li a1, 72
    addi a2, sp, 72
    li a3, 8
    addi a6, sp, 80
    console_floor
    .ifdef SMP_ELF
    li a4, 16777216             # bounded acquisition plus at most 64 UART bytes
    li a5, 16
    call syntrel_entry_stack_as_parallel_console
    .else
    li a4, 1048576
    li a5, 16
    call syntrel_entry_stack_as_console
    .endif
    bnez a0, error
    ld t0, 72(sp)
write_return:
    ld ra, 104(sp)
    addi sp, sp, 112
syscall_return:
    sd t0, 80(sp)
    ld t1, 256(sp)
    addi t1, t1, 4               # ecall always occupies four bytes
    sd t1, 256(sp)
    ret

.ifndef SMP_ELF
complete_task:
    addi sp, sp, -64
    sd ra, 56(sp)
    sd t0, 0(sp)
    sd a7, 8(sp)
    sd a0, 16(sp)
    sd a1, 24(sp)
    mv a0, sp
    li a1, 32
    addi a2, sp, 32
    li a3, 16
    li a4, 4096
    li a5, 16
    addi a6, sp, 48
    la a7, trap_stack_bottom
    call syntrel_entry_stack_as_completion
    bnez a0, error
    ld ra, 56(sp)
    ld t2, 32(sp)
    ld t3, 40(sp)
    addi sp, sp, 64
    la t0, state
    ld s0, 0(t0)
    .ifdef ELF_TASKS
    addi a1, t3, 1               # 1 = exit, 2 = user fault
    mv a2, t2
    .endif
    la t0, failed_slots
    ld t1, 0(t0)
    sll t3, t3, s0
    or t1, t1, t3
    sd t1, 0(t0)
    la t0, results
    slli t1, s0, 3
    add t0, t0, t1
    sd t2, 0(t0)
    # Discard the last timer snapshot even if no replacement is waiting.
    call context_address
    addi t1, t0, FRAME_BYTES
clear_context:
    sd zero, 0(t0)
    addi t0, t0, 8
    bltu t0, t1, clear_context
    .ifdef ELF_TASKS
    j retire_program
    .else
    la t0, state
    ld t1, 8(t0)
    li t2, 1
    sll t2, t2, s0
    not t2, t2
    and t1, t1, t2
    sd t1, 8(t0)
    beqz t1, all_done
    j select_after_exit
    .endif

all_done:
    csrw mie, zero
    la sp, trap_stack_top
    addi sp, sp, -32
    la s1, trap_stack_bottom
    la a0, results
    .ifdef ELF_TASKS
    la t0, summary_slots
    li t1, SLOT_COUNT
    sd t1, 0(t0)
    li a1, 136
    .else
    li a1, 32
    .endif
    mv a2, sp
    li a3, 1
    addi a6, sp, 24
    mv a7, s1
    .ifdef ELF_TASKS
    li a4, 1048576
    li a5, 16
    call syntrel_entry_stack_as_report_slots
    .else
    li a4, 1048576
    li a5, 16
    call syntrel_entry_stack_as_report
    .endif
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, report_failed
    lbu t1, 0(sp)
    beqz t1, report_failed
    .ifdef ELF_TASKS
    call print_results
    .endif
    la t1, failed_slots
    ld t1, 0(t1)
    li t0, 0x5555
    beqz t1, finish
    .if SLOT_COUNT > 2
    li t0, 0x103333             # aggregate failure, see per-PID results
    .else
    slli t1, t1, 16
    li t0, 0x83333              # exit status = 8 + fault mask
    add t0, t0, t1
    .endif
    j finish

# First call only arms the timer. Subsequent calls run under the trap vector.
choose_task:
    addi sp, sp, -32
    sd ra, 24(sp)
    la a0, state
    li a1, 24
    mv a2, sp
    li a3, 16
    li a4, 8192
    li a5, 16
    addi a6, sp, 16
    call syntrel_entry_stack_as_schedule
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, timer_failed
    la t0, state
    ld t1, 0(sp)
    ld t2, 8(sp)
    ld ra, 24(sp)
    addi sp, sp, 32
    sd t2, 16(t0)
    ld t2, 0(t0)
check_switch:
    li t3, SLOT_COUNT - 1
    bgtu t1, t3, timer_failed
    bgtu t2, t3, timer_failed
    ld t3, 8(t0)
    srl t3, t3, t1
    andi t3, t3, 1
    beqz t3, timer_failed
    sd t1, 0(t0)
    ret

# Exits can select a new occupant of the same slot. Never save the old
# trap frame here, even if a different slot is selected first.
select_after_exit:
    la sp, trap_stack_top
    addi sp, sp, -FRAME_BYTES
    la a7, trap_stack_bottom
    call choose_task
    j restore_selected

timer_select:
    la t3, trap_stack_top
    addi t3, t3, -FRAME_BYTES
    bne sp, t3, timer_failed
    la a7, trap_stack_bottom
    call choose_task
    beq t1, t2, resume_user
    mv s0, t2
    # Count only switches that interrupted the compiled worker itself.
    ld t3, 256(sp)
    .ifdef ELF_TASKS
    li t4, CODE_VA
    bltu t3, t4, save_context
    li t4, CODE_VA + 65536
    .else
    la t4, work_begin
    bltu t3, t4, save_context
    la t4, work_end
    .endif
    bgeu t3, t4, save_context
    .ifdef ELF_TASKS
    la t3, active_processes
    slli t4, t2, 4
    add t3, t3, t4
    ld t4, 8(t3)
    addi t4, t4, 1
    sd t4, 8(t3)
    .endif
    la t3, preemptions
    slli t2, t2, 3
    add t3, t3, t2
    ld t4, 0(t3)
    addi t4, t4, 1
    sd t4, 0(t3)

save_context:
    call context_address
    csrr t1, mscratch
    sd t1, 16(sp)
    addi t1, sp, 8               # skip x0
    addi t0, t0, 8
    addi t2, sp, FRAME_BYTES
save_word:
    ld t3, 0(t1)
    sd t3, 0(t0)
    addi t0, t0, 8
    addi t1, t1, 8
    bne t1, t2, save_word

restore_selected:
    la t0, state
    ld s0, 0(t0)
    call context_address
    ld t3, 16(t0)
    andi t4, t3, 15
    bnez t4, stack_failed
    li t4, USER_BOTTOM + 32
    li t5, USER_TOP
    bltu t3, t4, stack_failed
    bgtu t3, t5, stack_failed
    csrw mscratch, t3
    la sp, trap_stack_top
    addi sp, sp, -FRAME_BYTES
    addi t1, sp, 8
    addi t0, t0, 8
    addi t2, sp, FRAME_BYTES
restore_word:
    ld t3, 0(t0)
    sd t3, 0(t1)
    addi t0, t0, 8
    addi t1, t1, 8
    bne t1, t2, restore_word
    j resume_user
.endif
allocation_failed:
    li t0, 0x83333
    j finish
.option pop
