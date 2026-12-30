# Alternative bootstrap sharing the fault vector, trap stack and mret with start.S.
.set MULTITASK, 1
.include "start.S"

.section .task_pool,"aw",@nobits
.balign 4096
pool_base:
    .zero 33 * 4096
pool_limit:

.section .bss
.balign 16
task_bounds:
    .zero 32
other_context:
    .zero 272
state:
    .zero 24                    # current, ready mask, absolute deadline
results:
    .zero 16
preemptions:
    .zero 16
failed_slots:
    .zero 8

.section .text.start,"ax"
.option push
.option norelax
tasks_start:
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

    # Construct the suspended task's first mret. Slot 2 holds its private sp.
    la t0, other_context
    la t1, task_bounds
    ld t1, 24(t1)
    sd t1, 16(t0)
    la t1, task_start
    sd t1, 256(t0)
    li t1, 1
    sd t1, 64(t0)                # s0 = task index
    li t1, 128
    sd t1, 264(t0)               # MPP = U, MPIE = 1
    la t0, state
    li t1, 3
    sd t1, 8(t0)
    la a7, stack_bottom
    call choose_task
    la t0, task_bounds
    ld t1, 8(t0)
    csrw mscratch, t1
    la sp, trap_stack_top
    addi sp, sp, -272
    mv t0, sp
    addi t1, sp, 272
clear_first:
    sd zero, 0(t0)
    addi t0, t0, 8
    bltu t0, t1, clear_first
    la t0, task_start
    sd t0, 256(sp)
    li t0, 128
    sd t0, 264(sp)
    csrw mie, t0
    j resume_user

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

.section .text.start,"ax"
# Only three TOR ranges match U accesses. Check WARL readback before mret.
install_access:
    ld t0, 264(sp)
    li t1, 0x1800
    and t0, t0, t1
    bnez t0, protection_failed
    li t0, 128
    sd t0, 264(sp)
    la t0, state
    ld t0, 0(t0)
    slli t0, t0, 4
    la t1, task_bounds
    add t1, t1, t0
    ld t2, 0(t1)
    ld t3, 8(t1)
    la t0, user_begin
    la t1, user_end
    srli t0, t0, 2
    srli t1, t1, 2
    srli t2, t2, 2
    srli t3, t3, 2
    csrw pmpcfg2, zero           # virt reset profile has 16 PMP entries
    csrr a0, pmpcfg2
    bnez a0, protection_failed
    csrw pmpcfg0, zero
    csrw pmpaddr0, t0
    csrw pmpaddr1, t1
    csrw pmpaddr2, t2
    csrw pmpaddr3, t3
    la t4, user_data_begin
    la t5, user_data_end
    srli t4, t4, 2
    srli t5, t5, 2
    csrw pmpaddr4, t4
    csrw pmpaddr5, t5
    li t6, 0x09000b000d00        # TOR R, OFF, TOR RW, OFF, TOR RX, OFF
    csrw pmpcfg0, t6
    csrr a0, pmpcfg0
    bne a0, t6, protection_failed
    .irp n,0,1,2,3,4,5
    csrr a0, pmpaddr\n
    bne a0, t\n, protection_failed
    .endr
    sfence.vma
    ret
protection_failed:
    li t0, 0xc3333
    j finish

user_trap:
    csrr t0, mcause
    li t1, 8
    bne t0, t1, check_timer
    li t1, 2
    beq a7, t1, user_write
    j complete_task
check_timer:
    li t1, 0x8000000000000007
    bne t0, t1, complete_task
    # Reject an invalid outgoing stack before it can poison the ready queue.
    csrr t2, mscratch
    la t3, state
    ld t3, 0(t3)
    slli t3, t3, 4
    la t4, task_bounds
    add t4, t4, t3
    ld t3, 0(t4)
    ld t4, 8(t4)
    andi t5, t2, 15
    bnez t5, complete_task
    addi t3, t3, 32
    bltu t2, t3, complete_task
    bgtu t2, t4, complete_task
    la a7, trap_stack_bottom
    j choose_task

# ecall 2: write(a0=buffer, a1=count) -> a0=bytes written.
# Stacked register offsets below include the 96-byte private kernel frame.
user_write:
    addi sp, sp, -96
    sd ra, 88(sp)
    la t1, state
    ld t1, 0(t1)
    slli t1, t1, 4
    la t2, task_bounds
    add t2, t2, t1
    ld t3, 0(t2)
    ld t4, 8(t2)
    sd t3, 0(sp)
    sd t4, 8(sp)
    sd a0, 16(sp)
    sd a1, 24(sp)
    mv a0, sp
    li a1, 32
    addi a2, sp, 64
    li a3, 8
    li a4, 4096
    li a5, 16
    addi a6, sp, 80
    la a7, trap_stack_bottom
    call syntrel_entry_stack_as_write_size
    bnez a0, error
    ld t0, 64(sp)
    beqz t0, write_return
    li t1, 64
    bgtu t0, t1, error
    ld t1, 176(sp)               # saved a0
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
    li a4, 1048576
    li a5, 16
    addi a6, sp, 80
    la a7, trap_stack_bottom
    call syntrel_entry_stack_as_console
    bnez a0, error
    ld t0, 72(sp)
write_return:
    ld ra, 88(sp)
    addi sp, sp, 96
    sd t0, 80(sp)
    ld t1, 256(sp)
    addi t1, t1, 4               # ecall always occupies four bytes
    sd t1, 256(sp)
    ret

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
    la t0, failed_slots
    ld t1, 0(t0)
    sll t3, t3, s0
    or t1, t1, t3
    sd t1, 0(t0)
    la t0, results
    slli t1, s0, 3
    add t0, t0, t1
    sd t2, 0(t0)
    la t0, state
    ld t1, 8(t0)
    li t2, 1
    sll t2, t2, s0
    not t2, t2
    and t1, t1, t2
    sd t1, 8(t0)
    beqz t1, all_done
    la a7, trap_stack_bottom
    j choose_task

all_done:
    csrw mie, zero
    la sp, trap_stack_top
    addi sp, sp, -32
    la s1, trap_stack_bottom
    la a0, results
    li a1, 32                    # two sums and two preemption counters
    mv a2, sp
    li a3, 1
    li a4, 1048576
    li a5, 16
    addi a6, sp, 24
    mv a7, s1
    call syntrel_entry_stack_as_report
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, report_failed
    lbu t1, 0(sp)
    beqz t1, report_failed
    la t1, failed_slots
    ld t1, 0(t1)
    li t0, 0x5555
    beqz t1, finish
    slli t1, t1, 16
    li t0, 0x83333              # exit status = 8 + fault mask
    add t0, t0, t1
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
    bne t1, t2, check_switch
    ld t3, 8(t0)
    srl t3, t3, t2
    andi t3, t3, 1
    beqz t3, timer_failed
    j same_task
check_switch:
    # Only switch from a complete trap frame to a ready slot.
    la t3, trap_stack_top
    addi t3, t3, -272
    bne sp, t3, timer_failed
    li t3, 1
    bgtu t1, t3, timer_failed
    ld t3, 8(t0)
    srl t3, t3, t1
    andi t3, t3, 1
    beqz t3, timer_failed
    # Check the suspended sp against the incoming task's stack before mret.
    la t3, other_context
    ld t3, 16(t3)
    andi t4, t3, 15
    bnez t4, stack_failed
    la t4, task_bounds
    slli t5, t1, 4
    add t4, t4, t5
    ld t5, 8(t4)
    ld t4, 0(t4)
    addi t4, t4, 32             # reserve the task_start argument area
    bltu t3, t4, stack_failed
    bgtu t3, t5, stack_failed
    sd t1, 0(t0)

    csrr t3, mcause
    bgez t3, swap_context
    # Count only switches that interrupted the compiled worker itself.
    ld t3, 256(sp)
    la t4, work_begin
    bltu t3, t4, swap_context
    la t4, work_end
    bgeu t3, t4, swap_context
    la t3, preemptions
    slli t2, t2, 3
    add t3, t3, t2
    ld t4, 0(t3)
    addi t4, t4, 1
    sd t4, 0(t3)

swap_context:
    csrr t0, mscratch
    sd t0, 16(sp)
    la t0, other_context
    addi t1, sp, 8               # skip x0
    addi t0, t0, 8
    addi t2, sp, 272
swap_word:
    ld t3, 0(t0)
    ld t4, 0(t1)
    sd t4, 0(t0)
    sd t3, 0(t1)
    addi t0, t0, 8
    addi t1, t1, 8
    bne t1, t2, swap_word
    ld t0, 16(sp)
    csrw mscratch, t0
same_task:
    ret
allocation_failed:
    li t0, 0x83333
    j finish
.option pop
