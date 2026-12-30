# QEMU virt: one private U-mode computation per hart and per job.
.set ISOLATED, 1
.include "parallel_timer.S"

.section .bss,"aw",@nobits
.balign 4096
user_stacks: .zero HARTS * STACK_SIZE
user_stacks_end:
.equ TABLE_BYTES, 3 * 4096
hart_tables: .zero HARTS * TABLE_BYTES
hart_tables_end:
.equ USER_TOP, 0x801f0000
.equ USER_BOTTOM, USER_TOP - STACK_SIZE

.macro hart_root dst, tmp
    li \tmp, TABLE_BYTES
    mul \tmp, \tmp, s0
    la \dst, hart_tables
    add \dst, \dst, \tmp
.endm

# All harts finish scrubbing before the coordinator publishes the next job.
# Rotate backing stacks, keeping the same virtual addresses on every hart.
.macro private_stack dst, tmp, count
    li \count, HARTS
    addi \tmp, s4, -1
    remu \tmp, \tmp, \count
    add \tmp, \tmp, s0
    remu \tmp, \tmp, \count
    slli \tmp, \tmp, STACK_SHIFT
    la \dst, user_stacks
    add \dst, \dst, \tmp
.endm

.section .text.start,"ax"
.include "sv39.inc"

run_isolated:
    # Save the M-mode continuation on the trusted worker stack. The trap
    # handler locates it by mhartid, never by a user register.
    addi sp, sp, -128
    .set slot_offset, 0
    .irp reg,ra,gp,tp,s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11
    sd \reg, slot_offset(sp)
    .set slot_offset, slot_offset + 8
    .endr

    csrw mcounteren, zero
    csrw satp, zero
    csrr t0, satp
    bnez t0, protection_failed
    csrw pmpcfg0, zero
    csrw pmpcfg2, zero
    csrr t0, pmpcfg2
    bnez t0, protection_failed
    sfence.vma
    hart_root s9, t0
    private_stack s10, t0, t1
    addi sp, sp, -96
    mv s1, s9
    sd s1, 0(sp)
    la t0, user_begin
    sd t0, 8(sp)
    la t0, user_data_begin
    sd t0, 16(sp)
    sd s10, 24(sp)
    addi a7, s2, 16
    prepare_descriptors
    la a0, user_begin
    la a1, user_end
    ld a2, 56(sp)
    call map_pages
    la a0, user_data_begin
    la a1, user_data_end
    ld a2, 64(sp)
    call map_pages
    li a0, USER_BOTTOM
    li a1, USER_TOP
    ld a2, 72(sp)
    call map_pages
    ld s11, 32(sp)
    addi sp, sp, 96
    ld s1, 32(sp)
    srli t0, s9, 12
    li t1, 8 << 60
    or t0, t0, t1
    bne t0, s11, protection_failed

    la t0, user_begin
    la t1, user_end
    mv t2, s10
    li t3, STACK_SIZE
    add t3, t3, t2
    la t4, user_data_begin
    la t5, user_data_end
    la t6, syntrel_entry_stack_as_work
    bltu t6, t0, protection_failed
    bgeu t6, t1, protection_failed
    bgeu t4, t5, protection_failed
    .irp n,0,1,2,3,4,5
    srli t\n, t\n, 2
    csrw pmpaddr\n, t\n
    .endr
    # TOR pairs: immutable RX code, private RW stack, shared R constants.
    # Only the walker can reach this hart's tables. A/D are preset.
    srli a4, s9, 2
    li a5, TABLE_BYTES / 4
    add a5, a5, a4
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
    csrw satp, s11
    csrr t0, satp
    bne t0, s11, protection_failed
    sfence.vma
    call arm_local_timer
    la t0, user_entry
    csrw mepc, t0
    csrw mstatus, zero
    csrr t0, mstatus
    srli t0, t0, 11
    andi t0, t0, 3
    bnez t0, protection_failed

    # Only the four scalar arguments and private sp cross into U-mode.
    ld a0, 128(sp)
    ld a1, 136(sp)
    ld a2, 144(sp)
    ld a3, 152(sp)
    li sp, USER_TOP
    .irp n,1,3,4,5,6,7,8,9,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    li x\n, 0
    .endr
    mret

.section .user.entry,"ax"
user_entry:
    li a7, STACK_SIZE
    sub a7, sp, a7
    addi sp, sp, -64
    sd a0, 0(sp)
    sd a1, 8(sp)
    sd a2, 16(sp)
    sd a3, 24(sp)
    mv a0, sp
    li a1, 32
    addi a2, sp, 32
    li a3, RESULT_BYTES
    li a4, 30000000
    li a5, 16
    addi a6, sp, 56
    call syntrel_entry_stack_as_work
    ld a1, 32(sp)
    ld a2, 40(sp)
    ld a3, 48(sp)
    li a7, 1
    ecall
    unimp

.section .text.start,"ax"
user_timeout:
    li t0, 258
user_exit:
    # local_irq already checked MPP=U and saved all registers. Disable
    # interrupts and revoke permissions before trusting any result.
    csrw mie, zero
    csrw satp, zero
    csrr t1, satp
    bnez t1, protection_failed
    csrw pmpcfg0, zero
    csrr t1, pmpcfg0
    bnez t1, protection_failed
    sfence.vma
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
    .set slot_offset, 0
    .irp reg,ra,gp,tp,s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11
    ld \reg, slot_offset(t2)
    .set slot_offset, slot_offset + 8
    .endr

    # Only exit(status, job, hart, value) transfers a result. A failed
    # slot keeps its job tag. Bit 3 marks an error on slots 0..7.
    li t3, 8
    bne t0, t3, failed_slot
    li t0, 256
    ld t3, 136(sp)
    li t4, 1
    bne t3, t4, failed_slot
    ld t3, 80(sp)
    bnez t3, failed_slot
    ld t3, 88(sp)
    bne t3, s4, failed_slot
    ld t3, 96(sp)
    bne t3, s0, failed_slot
    ld t0, 104(sp)
    mv t3, s0
    j store_slot
failed_slot:
    ori t3, s0, 8
store_slot:
    la t4, results
    li t5, RESULT_BYTES
    mul t5, t5, s0
    add t4, t4, t5
    sd s4, 0(t4)
    sd t3, 8(t4)
    sd t0, 16(t4)
    mv sp, t2
    private_stack t0, t1, t3
    li t1, STACK_SIZE
    call scrub
    hart_root t0, t3
    li t1, TABLE_BYTES
    call scrub
    sfence.vma
    ld ra, 0(sp)
    addi sp, sp, 128
    ret
scrub:
    add t1, t1, t0
scrub_word:
    sd zero, 0(t0)
    addi t0, t0, 8
    bltu t0, t1, scrub_word
    ret
protection_failed:
    li t0, 0xc3333
    j finish
