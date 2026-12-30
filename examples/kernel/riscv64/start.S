# QEMU virt, M-mode, no firmware. Only hart zero runs the kernel.
.equ FRAME_BYTES, 272          # x0..x31, mepc, mstatus
.section .text.start,"ax"
.globl _start
_start:
    .option push
    .option norelax
    csrci mstatus, 8
    csrw mie, zero
    # No stack, BSS or device access before choosing the boot hart.
    csrr t0, mhartid
    bnez t0, park
    la t0, trap_stack_top
    csrw mscratch, t0
    la t0, trap_entry
    csrw mtvec, t0
    la sp, stack_top
    la t0, bss_start
    la t1, bss_end
1:  bgeu t0, t1, 2f
    sd zero, 0(t0)
    addi t0, t0, 8
    j 1b

    .ifdef MULTITASK
2:  j tasks_start
    .else
    # Arm the first deadline with interrupts disabled. Wait for two real ticks.
2:  la a7, stack_bottom
    call timer_update
    li t0, 128
    csrw mie, t0
    csrsi mstatus, 8
    la t0, timer_state
    li t1, 2
wait_ticks:
    ld t2, 0(t0)
    bltu t2, t1, wait_ticks
    csrci mstatus, 8
    csrw mie, zero
    bne t2, t1, fail

    # Packed syntrel_entry_stack ABI, see compiler/include/lang/native_abi.h.
    addi sp, sp, -32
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
    .endif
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

    .ifndef MULTITASK
    # Both callers supply the bottom of their current stack in a7.
timer_update:
    addi sp, sp, -32
    sd ra, 24(sp)
    la a0, timer_state
    li a1, 16
    mv a2, sp
    li a3, 16
    li a4, 4096
    li a5, 12
    addi a6, sp, 16
    call syntrel_entry_stack_as_tick
    li t0, 40
    beq a0, t0, stack_failed
    bnez a0, timer_failed
    la t0, timer_state
    ld t1, 0(sp)
    ld t2, 8(sp)
    sd t2, 8(t0)
    sd t1, 0(t0)
    ld ra, 24(sp)
    addi sp, sp, 32
    ret
    .endif
timer_failed:
    li t0, 0x73333
    j finish

    # No access through the interrupted sp. Save x5 before using it as scratch.
    .balign 4
trap_entry:
    csrrw sp, mscratch, sp
    addi sp, sp, -FRAME_BYTES
    sd t0, 40(sp)
    la t0, nested_trap
    csrw mtvec, t0
    sd t1, 48(sp)
    csrr t0, mcause
    .ifdef MULTITASK
    # Dispatch U traps on the trusted stack, never through the saved user sp.
    csrr t1, mstatus
    srli t1, t1, 11
    andi t1, t1, 3
    beqz t1, timer_interrupt
    .else
    li t1, 0x8000000000000007
    beq t0, t1, timer_interrupt

    .endif
    # Unhandled machine traps are terminal.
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

    # Slots 8*n hold xN. x2 stays in mscratch, x5 and x6 are saved above.
    # No F or V registers are used by the RV64IMAC profile.
timer_interrupt:
    .irp n,1,3,4,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    sd x\n, (8 * \n)(sp)
    .endr
    csrr t0, mepc
    csrr t1, mstatus
    sd t0, 256(sp)
    sd t1, 264(sp)
    .ifdef MULTITASK
    call user_trap
resume_user:
    call install_access
    .else
    la a7, trap_stack_bottom
    call timer_update
    .endif
    ld t0, 256(sp)
    ld t1, 264(sp)
    csrw mepc, t0
    csrw mstatus, t1
    .irp n,1,3,4,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld x\n, (8 * \n)(sp)
    .endr
    la t0, trap_entry
    csrw mtvec, t0
    ld t0, 40(sp)
    addi sp, sp, FRAME_BYTES
    csrrw sp, mscratch, sp
    mret

    .balign 4
nested_trap:
    la t0, park
    csrw mtvec, t0
    li t0, 0x53333
    j finish
    .option pop

.section .bss
.balign 8
timer_state:
    .zero 16
