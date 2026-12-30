# QEMU virt, RV64IMAC, M-mode without firmware. Define BATCH to link a Syntrel job source.
.ifndef HARTS
.equ HARTS, 4
.endif
.ifndef ITEMS
.equ ITEMS, 100003
.endif
.if HARTS < 1 || HARTS > 8 || ITEMS < 0 || ITEMS > 1000000
.error "expected 1..8 harts and 0..1000000 items"
.endif
.equ RESULT_BYTES, 3 * 8
.equ NUMBERED_OFFSET, 24 + 8 * RESULT_BYTES
.equ STACK_SHIFT, 14
.equ STACK_SIZE, 1 << STACK_SHIFT
.if STACK_SIZE < 16384
.error "worker and IRQ stacks require at least 16 KiB"
.endif

# The boot gate is loaded from the image, never cleared concurrently with reads.
.section .data,"aw"
.balign 8
initialized: .dword 0
.section .bss,"aw",@nobits
.balign 64
arrived: .zero 8
.ifndef SMP_ELF
issued: .zero 8
done: .zero HARTS * 8
.balign 64
# Packed report arguments: count, workers, job, eight tagged triples, Bool.
report_args: .zero 24
results: .zero 8 * RESULT_BYTES
numbered: .zero 1
.endif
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
    addi sp, sp, -48
    mv s3, sp
    li s1, 0x5a17c000
    add s1, s1, s0
    sd s1, 0(s2)
    li s4, 0                 # last job taken by this hart
    .ifndef SMP_ELF
    la s5, issued
    la s6, report_args
    la s7, done
    slli t0, s0, 3
    add s7, s7, t0
    .endif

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
    .ifdef SMP_ELF
    j schedule_elf
    .else
    bnez s0, wait_job
dispatch:
    # Hart zero is the sole publisher. No slot can be reused until report
    # has validated the previous job and finished reading every result.
    .ifdef BATCH
    sd s4, 0(sp)
    mv a0, sp
    li a1, 8
    addi a2, sp, 8
    li a3, 16
    li a4, 1000000
    li a5, 16
    addi a6, sp, 32
    addi a7, s2, 16
    call syntrel_entry_stack_as_next_job
    bnez a0, error
    bne sp, s3, corrupt
    ld t0, 0(s2)
    bne t0, s1, corrupt
    ld t0, 8(sp)
    ld t1, 16(sp)
    beqz t0, success
    li t2, 1
    sb t2, NUMBERED_OFFSET(s6)
    .else
    bnez s4, success
    li t0, 1
    li t1, ITEMS
    .endif
    addi t2, s4, 1
    bne t0, t2, invalid_job
    li t2, -1               # reserved stop token, never wrap a job number
    beq t0, t2, invalid_job
    li t2, 1000000
    bgtu t1, t2, invalid_job
    sd t1, 0(s6)
    li t2, HARTS
    sd t2, 8(s6)
    sd t0, 16(s6)
    fence rw, w
    sd t0, 0(s5)
wait_job:
    ld t0, 0(s5)
    beq t0, s4, wait_job
    li t1, -1
    beq t0, t1, park
    addi t1, s4, 1
    bne t0, t1, invalid_job
    fence r, rw
    ld t1, 16(s6)
    bne t0, t1, invalid_job
    ld t1, 0(s7)
    bne t1, s4, invalid_job
    mv s4, t0
    ld t1, 0(s6)
    sd t1, 0(sp)
    li t1, HARTS
    sd t1, 8(sp)
    sd s0, 16(sp)
    sd s4, 24(sp)
    .ifdef ISOLATED
    call run_isolated
    .else
    .ifdef LOCAL_TIMERS
    call arm_local_timer
    .endif
    mv a0, sp
    li a1, 32
    la a2, results
    li t0, RESULT_BYTES
    mul t0, t0, s0
    add a2, a2, t0
    li a3, RESULT_BYTES
    li a4, 30000000
    li a5, 16
    addi a6, sp, 32
    addi a7, s2, 16
    .ifdef LOCAL_TIMERS
    csrsi mstatus, 8
    .endif
    call syntrel_entry_stack_as_partial
    bnez a0, error
    .ifdef LOCAL_TIMERS
    call await_local_timer
    .endif
    .endif
    bne sp, s3, corrupt
    ld t0, 0(s2)
    bne t0, s1, corrupt

    fence rw, w
    sd s4, 0(s7)
    bnez s0, wait_job

    la t0, done
    li t1, HARTS
    rdtime t3
    li t4, 100000000
join:
    ld t2, 0(t0)
    beq t2, s4, joined
    addi t5, s4, -1
    bne t2, t5, invalid_job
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
    li a1, NUMBERED_OFFSET + 1
    mv a2, sp
    li a3, 1
    li a4, 1000000
    li a5, 16
    addi a6, sp, 32
    addi a7, s2, 16
    call syntrel_entry_stack_as_report
    bnez a0, error
    bne sp, s3, corrupt
    ld t0, 0(s2)
    bne t0, s1, corrupt
    lbu t0, 0(sp)
    beqz t0, corrupt
    j dispatch
success:
    li t0, -1
    fence rw, w
    sd t0, 0(s5)
    li t0, 0x5555
    j finish
    .endif
invalid_job:
    li t0, 0x73333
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
