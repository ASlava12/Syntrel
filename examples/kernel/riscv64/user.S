# The kernel supplies a private 64 KiB stack in U-mode.
.section .text.entry,"ax"
.globl _user
_user:
    .option norelax
    li a7, 65536
    sub a7, sp, a7
    addi sp, sp, -32
    mv a0, sp
    li a1, 0
    mv a2, sp
    li a3, 8
    li a4, 80000000
    li a5, 16
    addi a6, sp, 16
    call syntrel_entry_stack_as_program
    ld a1, 0(sp)
    li a7, 1
    ecall
    unimp
