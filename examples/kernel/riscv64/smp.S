# A wave contains up to one independent user ELF per hart. Only hart zero
# touches the allocator, before release and after acquiring all completions.
.set SMP_ELF, 1
.include "elf.S"
.include "continuation.inc"

.section .bss
.balign 8
state: .zero 16
batch_failed: .zero 8
uart_lock: .zero 8

.section .text.start,"ax"
prepare_wave:
    save_worker
    la sp, stack_top
    addi sp, sp, -16
    sd s4, 8(sp)
    li s0, 0
retire_next:
    la s7, active_processes
    slli t0, s0, 4
    add s7, s7, t0
    ld t0, 0(s7)
    beqz t0, retired
    sd zero, 0(s7)
    li a0, 1
    call dispatch_event
    call release_slot
retired:
    addi s0, s0, 1
    li t0, HARTS
    bltu s0, t0, retire_next
    la t0, state
    ld t0, 8(t0)
    bnez t0, corrupt
    la t0, last_pid
    ld s6, 0(t0)
    li t0, IMAGE_COUNT
    beq s6, t0, drained
    addi s6, s6, 1
    li s10, 0
    j dispatch_next
slot_idle:
    la t0, state
    ld t0, 8(t0)
    beqz t0, drained
    ld t0, 8(sp)
    addi t0, t0, 1
    j wave_ready
drained:
    fence iorw, iorw
    call print_results
    la t0, batch_failed
    ld t0, 0(t0)
    beqz t0, 1f
    li t0, 0x103333
    j finish
1:
    li t0, 0
wave_ready:
    la sp, worker_stacks
    li t1, STACK_SIZE - 48 - 128
    add sp, sp, t1
    load_worker sp
    addi sp, sp, 128
    ret

run_isolated:
    la t0, active_processes
    slli t1, s0, 4
    add t0, t0, t1
    ld t0, 0(t0)
    beqz t0, idle_hart
    save_worker
    csrw mcounteren, zero
    # Code was copied by another hart. The acquire in wait_job orders
    # data reads, but each executing hart must synchronize fetch locally.
    fence.i
    call install_access
    call arm_local_timer
    la t0, programs
    slli t1, s0, 6
    add t0, t0, t1
    ld t0, 0(t0)
    csrw mepc, t0
    csrw mstatus, zero
    csrr t0, mstatus
    srli t0, t0, 11
    andi t0, t0, 3
    bnez t0, protection_failed
    li sp, USER_TOP
    .irp n,1,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    li x\n, 0
    .endr
    mret
idle_hart:
    ret

elf_syscall:
    li t1, 8
    bne t0, t1, user_exit
    li t1, 2
    bne a7, t1, check_pid
    call user_write
    j resume_irq
check_pid:
    li t1, 3
    bne a7, t1, user_exit
    csrr t0, mhartid
    slli t0, t0, 4
    la t1, active_processes
    add t0, t0, t1
    ld t0, 0(t0)
    beqz t0, corrupt
    call syscall_return
    j resume_irq

user_timeout:
    li t0, 258
user_exit:
    csrw mie, zero
    csrw satp, zero
    csrw pmpcfg0, zero
    csrw pmpcfg2, zero
    sfence.vma
    csrr t1, satp
    bnez t1, protection_failed
    csrr t1, pmpcfg0
    bnez t1, protection_failed
    csrr t1, pmpcfg2
    bnez t1, protection_failed
    restore_worker
    # completion(cause, syscall, status, value) reads only saved registers.
    mv t3, sp
    mv sp, t2
    addi sp, sp, -64
    sd t0, 0(sp)
    ld t0, 136(t3)
    sd t0, 8(sp)
    ld t0, 80(t3)
    sd t0, 16(sp)
    ld t0, 88(t3)
    sd t0, 24(sp)
    mv a0, sp
    li a1, 32
    addi a2, sp, 32
    li a3, 16
    li a4, 4096
    li a5, 16
    addi a6, sp, 48
    addi a7, s2, 16
    call syntrel_entry_stack_as_completion
    bnez a0, error
    la t0, active_processes
    slli t1, s0, 4
    add t0, t0, t1
    ld a0, 0(t0)
    ld a1, 40(sp)
    addi a1, a1, 1
    ld a2, 32(sp)
    li a3, 0                    # no process switches within a wave
    call store_record
    ld ra, 64(sp)
    addi sp, sp, 192
    ret

timer_failed:
report_failed:
    j corrupt
