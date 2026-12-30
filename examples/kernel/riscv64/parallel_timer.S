# Optional timed variant of the parallel image. The ordinary image needs
# neither a timer object nor space for machine interrupt stacks.
.set LOCAL_TIMERS, 1
.include "parallel.S"

.section .bss,"aw",@nobits
.balign 64
# Low 32 bytes per stack: sentinel, count, deadline, padding.
irq_stacks: .zero HARTS * STACK_SIZE
irq_stacks_end:

.section .text.start,"ax"
.equ IRQ_FRAME, 272
arm_local_timer:
    la s8, irq_stacks
    slli t0, s0, STACK_SHIFT
    add s8, s8, t0
    not t0, s1
    sd t0, 0(s8)
    sd zero, 8(s8)
    sd zero, 16(s8)
    li t0, STACK_SIZE
    add t0, t0, s8
    csrw mscratch, t0
    la t0, local_irq
    csrw mtvec, t0
    addi a0, s8, 8
    addi a7, s2, 16
    addi sp, sp, -16
    sd ra, 0(sp)
    call timer_step
    ld ra, 0(sp)
    addi sp, sp, 16
    li t0, 128
    csrw mie, t0
    ret

# Even a job with no items must receive both deadlines before its stack
# can be reused. Keep a bound on the wait if a comparator is misdirected.
await_local_timer:
    rdtime t0
    li t1, 20000000
    li t2, 2
1:  ld t3, 8(s8)
    beq t3, t2, 2f
    rdtime t4
    sub t4, t4, t0
    bltu t4, t1, 1b
    li t0, 0x83333
    j finish
2:  csrci mstatus, 8
    csrw mie, zero
    la t0, trap
    csrw mtvec, t0
    ld t0, 0(s8)
    not t1, s1
    bne t0, t1, corrupt
    csrr t0, mscratch
    li t1, STACK_SIZE
    add t1, t1, s8
    bne t0, t1, corrupt
    ret

# a0 points to the local (count, deadline) pair. a7 is the floor of
# whichever stack is active. Inputs and outputs must not alias.
timer_step:
    addi sp, sp, -48
    sd ra, 40(sp)
    sd a0, 32(sp)
    li a1, 16
    mv a2, sp
    li a3, 16
    li a4, 4096
    li a5, 12
    addi a6, sp, 16
    call syntrel_entry_stack_as_tick
    bnez a0, error
    ld t0, 32(sp)
    ld t1, 0(sp)
    ld t2, 8(sp)
    sd t2, 8(t0)
    sd t1, 0(t0)
    ld ra, 40(sp)
    addi sp, sp, 48
    ret

.balign 4
local_irq:
    # Never dereference the interrupted stack. A nested exception takes
    # the terminal vector instead of swapping the two stacks again.
    csrrw sp, mscratch, sp
    addi sp, sp, -IRQ_FRAME
    sd t0, 40(sp)
    la t0, trap
    csrw mtvec, t0
    .irp n,1,3,4,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    sd x\n, (8 * \n)(sp)
    .endr
    csrr t0, mscratch
    sd t0, 16(sp)
    csrr t0, mepc
    sd t0, 256(sp)
    csrr t0, mstatus
    sd t0, 264(sp)
    csrr t0, mcause
    li t1, 0x8000000000000007
    .ifdef ISOLATED
    csrr t2, mstatus
    srli t2, t2, 11
    andi t2, t2, 3
    bnez t2, trap
    .ifdef SMP_ELF
    bne t0, t1, elf_syscall
    .else
    bne t0, t1, user_exit
    .endif
    .else
    bne t0, t1, trap
    .endif

    # Recompute the private region without trusting interrupted registers.
    csrr t0, mhartid
    slli t0, t0, STACK_SHIFT
    la s8, irq_stacks
    add s8, s8, t0
    li t0, STACK_SIZE - IRQ_FRAME
    add t0, t0, s8
    bne sp, t0, corrupt
    addi a0, s8, 8
    addi a7, s8, 32
    call timer_step
    .ifdef ISOLATED
    ld t0, 8(s8)
    beqz t0, user_timeout
    .endif
resume_irq:
    ld t0, 256(sp)
    ld t1, 264(sp)
    csrw mepc, t0
    csrw mstatus, t1
    ld t0, 16(sp)
    csrw mscratch, t0
    .irp n,1,3,4,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld x\n, (8 * \n)(sp)
    .endr
    la t0, local_irq
    csrw mtvec, t0
    ld t0, 40(sp)
    addi sp, sp, IRQ_FRAME
    csrrw sp, mscratch, sp
    mret
