# QEMU virt, one hart, M-mode, no firmware.
.section .text.start,"ax"
.globl _start
_start:
    .option push
    .option norelax
    csrci mstatus, 8
    la t0, trap_entry
    csrw mtvec, t0
    la sp, stack_top
    la t0, bss_start
    la t1, bss_end
1:  bgeu t0, t1, 2f
    sd zero, 0(t0)
    addi t0, t0, 8
    j 1b

    # Packed syntrel_entry_stack ABI, see compiler/include/lang/native_abi.h.
2:  addi sp, sp, -32
    li t0, 0x53000
    sd t0, 0(sp)
    mv a0, sp
    li a1, 8
    addi a2, sp, 8
    li a3, 8
    li a4, 65536
    li a5, 16
    addi a6, sp, 16
    la a7, stack_bottom
    call syntrel_entry_stack
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, error
    ld a0, 8(sp)
    li t0, 83
    bne a0, t0, fail
    li t0, 0x5555
    j finish
stack_failed:
    li t0, 0x63333
    j finish
error:
    li t0, 0x23333
    j finish
fail:
    li t0, 0x13333
finish:
    # SiFive test device, 0 success, upper halfword is failure status.
    li t1, 0x100000
    fence iorw, iorw
    sw t0, 0(t1)
    .balign 4
park:
    wfi
    j park

    # Terminal traps only. Never dereference the interrupted stack or return.
    .balign 4
trap_entry:
    la t0, nested_trap
    csrw mtvec, t0
    csrr t0, mcause
    csrr t1, mepc
    csrr t2, mtval
    la sp, trap_stack_top
    addi sp, sp, -32
    sd t0, 0(sp)
    sd t1, 8(sp)
    sd t2, 16(sp)
    mv a0, sp
    li a1, 24
    addi a2, sp, 24
    li a3, 1
    li a4, 1048576
    li a5, 16
    addi a6, sp, 28
    la a7, trap_stack_bottom
    call syntrel_entry_stack_as_fault
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, report_failed
    lbu t1, 24(sp)
    beqz t1, report_failed
    li t0, 0x33333
    j finish
report_failed:
    li t0, 0x43333
    j finish

    .balign 4
nested_trap:
    la t0, park
    csrw mtvec, t0
    li t0, 0x53333
    j finish
    .option pop
