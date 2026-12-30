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
    la a2, result
    li a3, 8
    la t0, step_budget
    ld a4, 0(t0)
    li a5, 16
    addi a6, sp, 16
    call syntrel_entry_stack_as_program
    la t0, result
    ld a1, 0(t0)
    li a7, 1
    ecall
    unimp

.section .data,"aw"
.balign 8
step_budget:
    .quad 80000000

.section .bss,"aw",@nobits
.balign 8
result:
    .zero 8
