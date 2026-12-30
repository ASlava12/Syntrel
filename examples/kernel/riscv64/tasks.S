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
    csrr t1, mstatus
    li t2, 0x1880               # MPP = M, MPIE = 1
    or t1, t1, t2
    sd t1, 264(t0)
    la t0, state
    li t1, 3
    sd t1, 8(t0)
    la a7, stack_bottom
    call choose_task
    la t0, task_bounds
    ld sp, 8(t0)
    li t0, 128
    csrw mie, t0
    csrsi mstatus, 8

task_start:
    la t0, state
    ld s0, 0(t0)
    addi sp, sp, -32
    la s1, task_bounds
    slli t0, s0, 4
    add s1, s1, t0
    ld s1, 0(s1)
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
    csrci mstatus, 8
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, error
    la t0, results
    slli t1, s0, 3
    add t0, t0, t1
    ld t2, 16(sp)
    sd t2, 0(t0)
    la t0, state
    ld t1, 8(t0)
    li t2, 1
    sll t2, t2, s0
    not t2, t2
    and t1, t1, t2
    sd t1, 8(t0)
    beqz t1, all_done
    csrsi mstatus, 8
wait_other:
    wfi
    j wait_other

all_done:
    csrw mie, zero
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
    li t0, 0x5555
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
    beq t1, t2, same_task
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
