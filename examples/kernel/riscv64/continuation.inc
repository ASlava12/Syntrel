# IRQ_FRAME is on a separate stack. Return the trusted saved frame in t2.
.macro save_worker
    # Save the M-mode continuation on the trusted worker stack. The trap
    # handler locates it by mhartid, never by a user register.
    addi sp, sp, -128
    .set slot_offset, 0
    .irp reg,ra,gp,tp,s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11
    sd \reg, slot_offset(sp)
    .set slot_offset, slot_offset + 8
    .endr
.endm

.macro load_worker base
    .set slot_offset, 0
    .irp reg,ra,gp,tp,s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11
    ld \reg, slot_offset(\base)
    .set slot_offset, slot_offset + 8
    .endr
.endm

.macro restore_worker
    csrr t1, mhartid
    la t2, irq_stacks
    slli t3, t1, STACK_SHIFT
    add t2, t2, t3
    li t4, STACK_SIZE - IRQ_FRAME
    add t4, t4, t2
    bne sp, t4, corrupt
    ld t4, 0(t2)
    li t5, 0x5a17c000
    add t5, t5, t1
    not t5, t5
    bne t4, t5, corrupt
    la t2, worker_stacks
    add t2, t2, t3
    li t4, STACK_SIZE - 48 - 128
    add t2, t2, t4
    load_worker t2
.endm
