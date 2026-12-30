# QEMU virt, RV64IMAC, M-mode without firmware. One parallel job per boot.
.ifndef HARTS
.equ HARTS, 4
.endif
.ifndef ITEMS
.equ ITEMS, 100003
.endif
.if HARTS < 1 || HARTS > 8 || ITEMS < 0 || ITEMS > 1000000
.error "expected 1..8 harts and 0..1000000 items"
.endif
.equ STACK_SHIFT, 14
.equ STACK_SIZE, 1 << STACK_SHIFT

# The boot gate is loaded from the image, never cleared concurrently with reads.
.section .data,"aw"
.balign 8
initialized: .dword 0
.section .bss,"aw",@nobits
.balign 64
arrived: .zero 8
done: .zero HARTS * 8
.balign 64
# Packed report arguments: count, workers, eight result slots.
report_args: .zero 16
sums: .zero 64
.balign 64
worker_stacks: .zero HARTS * STACK_SIZE
worker_stacks_end:

.section .text.start,"ax"
.option norelax
.globl _start
_start:
    csrci mstatus, 8
    csrw mie, zero
    la t0, trap
    csrw mtvec, t0
    csrr s0, mhartid
    li t0, HARTS
    bgeu s0, t0, park
    la t2, initialized
    bnez s0, wait_init
    la t0, bss_start
    la t1, bss_end
clear:
    bgeu t0, t1, publish
    sd zero, 0(t0)
    addi t0, t0, 8
    j clear
publish:
    li t0, 1
    fence rw, w
    sd t0, 0(t2)
wait_init:
    ld t0, 0(t2)
    beqz t0, wait_init
    fence r, rw

    la s2, worker_stacks
    slli t0, s0, STACK_SHIFT
    add s2, s2, t0
    li t0, STACK_SIZE
    add sp, s2, t0
    addi sp, sp, -32
    mv s3, sp
    li s1, 0x5a17c000
    add s1, s1, s0
    sd s1, 0(s2)
    li t0, ITEMS
    sd t0, 0(sp)
    li t0, HARTS
    sd t0, 8(sp)
    sd s0, 16(sp)

    # Every active hart has prepared its own stack before the first call.
    la t0, arrived
    li t1, 1
    sll t1, t1, s0
    amoor.d.rl zero, t1, (t0)
    li t1, (1 << HARTS) - 1
    rdtime t3
    li t4, 20000000
wait_all:
    ld t2, 0(t0)
    beq t2, t1, run
    rdtime t5
    sub t5, t5, t3
    bltu t5, t4, wait_all
    li t0, 0x33333
    j finish
run:
    fence r, rw
    mv a0, sp
    li a1, 24
    la a2, sums
    slli t0, s0, 3
    add a2, a2, t0
    li a3, 8
    li a4, 30000000
    li a5, 16
    addi a6, sp, 24
    addi a7, s2, 16
    call syntrel_entry_stack_as_partial
    bnez a0, error
    bne sp, s3, corrupt
    ld t0, 0(s2)
    bne t0, s1, corrupt

    la t0, done
    slli t1, s0, 3
    add t0, t0, t1
    li t1, 1
    fence rw, w
    sd t1, 0(t0)
    bnez s0, park

    la t0, done
    li t1, HARTS
    rdtime t3
    li t4, 100000000
join:
    ld t2, 0(t0)
    bnez t2, joined
    rdtime t5
    sub t5, t5, t3
    bltu t5, t4, join
    li t0, 0x53333
    j finish
joined:
    addi t0, t0, 8
    addi t1, t1, -1
    bnez t1, join
    fence r, rw
    la a0, report_args
    li t0, ITEMS
    sd t0, 0(a0)
    li t0, HARTS
    sd t0, 8(a0)
    li a1, 80
    mv a2, sp
    li a3, 1
    li a4, 1000000
    li a5, 16
    addi a6, sp, 24
    addi a7, s2, 16
    call syntrel_entry_stack_as_report
    bnez a0, error
    bne sp, s3, corrupt
    ld t0, 0(s2)
    bne t0, s1, corrupt
    lbu t0, 0(sp)
    beqz t0, corrupt
    li t0, 0x5555
    j finish
.balign 4
trap:
    li t0, 0x43333
    j finish
error:
    li t0, 40
    beq a0, t0, stack_failed
    li t0, 0x23333
    j finish
stack_failed:
    li t0, 0x63333
    j finish
corrupt:
    li t0, 0x13333
finish:
    li t1, 0x100000
    fence iorw, iorw
    sw t0, 0(t1)
park:
    wfi
    j park
