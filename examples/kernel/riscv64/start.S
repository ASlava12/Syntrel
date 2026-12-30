# QEMU virt, one hart, M-mode, no firmware.
.section .text.start,"ax"
.globl _start
_start:
    .option push
    .option norelax
    la sp, stack_top
    la t0, bss_start
    la t1, bss_end
1:  bgeu t0, t1, 2f
    sd zero, 0(t0)
    addi t0, t0, 8
    j 1b

    # Packed syntrel_entry ABI, see compiler/include/lang/native_abi.h.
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
    call syntrel_entry
    bnez a0, error
    ld a0, 8(sp)
    li t0, 83
    bne a0, t0, fail
    li t0, 0x5555
    j finish
error:
    li t0, 0x23333
    j finish
fail:
    li t0, 0x13333
finish:
    # SiFive test device, 0 success, 1 unexpected value, 2 Syntrel error.
    li t1, 0x100000
    fence iorw, iorw
    sw t0, 0(t1)
3:  wfi
    j 3b
    .option pop
