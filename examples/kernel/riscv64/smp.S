# Each hart owns one execution slot. Only the ticket holder uses the
# bootstrap stack, changes the FIFO or allocates and releases physical pages.
.set SMP_ELF, 1
.include "elf.S"
.include "continuation.inc"

.section .bss
.balign 8
state: .zero 16
queue_failed: .zero 8
uart_lock: .zero 8

.section .text.start,"ax"
# The sender runs under the allocator lock on the bootstrap stack.
# Only a remote target needs an MSIP. The local hart rechecks its PID
# directly on leaving the dispatcher.
notify_peer:
    csrr t0, mhartid
    beq t0, s0, notified
    addi sp, sp, -48
    sd ra, 40(sp)
    sd s0, 0(sp)
    li t0, HARTS
    sd t0, 8(sp)
    mv a0, sp
    li a1, 16
    addi a2, sp, 16
    li a3, 1
    li a4, 4096
    li a5, 16
    addi a6, sp, 24
    la a7, stack_bottom
    call syntrel_entry_stack_as_notify
    bnez a0, error
    lbu t0, 16(sp)
    beqz t0, invalid_job
    ld ra, 40(sp)
    addi sp, sp, 48
notified:
    ret

schedule_elf:
    beqz s0, enter_dispatch
wait_pid:
    # Keep global MIE clear so an IPI cannot trap between the last check
    # and WFI. MSIE alone lets a pending level wake the local hart.
    csrci mstatus, 8
    li t0, 8
    csrw mie, t0
    csrr t1, mie
    bne t0, t1, corrupt
check_pid_again:
    # Clear before reading the mailbox. The MMIO fences in clear_ipi
    # and signal_hart ensure either a visible PID or a pending wakeup.
    addi sp, sp, -16
    mv a0, sp
    li a1, 0
    addi a2, sp, 8
    li a3, 1                    # packed Unit
    li a4, 4096
    li a5, 16
    mv a6, sp
    addi a7, s2, 16
    call syntrel_entry_stack_as_acknowledge
    bnez a0, error
    addi sp, sp, 16
    # s7 points to the last published PID for this slot. PIDs never wrap
    # or repeat in the embedded queue, including after rejected images.
    ld t0, 0(s7)
    bne t0, s4, new_pid
idle_wait:
    wfi
    j check_pid_again
new_pid:
    csrw mie, zero
    bltu t0, s4, invalid_job
    li t1, IMAGE_COUNT
    bgtu t0, t1, invalid_job
    fence r, rw
    la t1, active_processes
    slli t2, s0, 4
    add t1, t1, t2
    ld t1, 0(t1)
    bne t1, t0, invalid_job
    mv s4, t0
    call run_isolated
    bne sp, s3, corrupt
    ld t0, 0(s2)
    bne t0, s1, corrupt

# Private 32-byte frame: ticket, result, step counter, padding.
.macro ticket_call fn, inputs, outputs
    mv a0, sp
    li a1, \inputs
    addi a2, sp, 8
    li a3, \outputs
    li a4, 65536
    li a5, 16
    addi a6, sp, 16
    addi a7, s2, 16
    call syntrel_entry_stack_as_\fn
    bnez a0, error
.endm

enter_dispatch:
    # User access has already been revoked locally. Wait on the private
    # stack, keeping the shared stack exclusive through the last load.
    save_worker
    addi sp, sp, -32
    ticket_call take_ticket, 0, 8
    ld t0, 8(sp)
    sd t0, 0(sp)
wait_ticket:
    ticket_call wait_turn, 8, 1
    lbu t0, 8(sp)
    beqz t0, wait_ticket
    mv t0, sp
    la sp, stack_top
    addi sp, sp, -16
    sd t0, 0(sp)
    bnez s4, retire_local
    # Only hart zero enters before completing a PID.
    li s6, 1
    li s10, 0
    j dispatch_next
retire_local:
    la s7, active_processes
    slli t0, s0, 4
    add s7, s7, t0
    ld t0, 0(s7)
    bne t0, s4, corrupt
    sd zero, 0(s7)
    li a0, 1
    call dispatch_event
    call release_slot
    j dispatch_next

slot_idle:
    # The dispatcher may have stopped on a temporary shortage of pages.
    # An active peer will retry the same FIFO head when it exits.
    la t0, state
    ld t0, 8(t0)
    beqz t0, drained
    # Restore the private stack and trusted floor before releasing.
    ld sp, 0(sp)
    addi t0, sp, 32
    load_worker t0
    ticket_call pass_turn, 8, 1
    lbu t0, 8(sp)
    beqz t0, corrupt
    addi sp, sp, 160
    j wait_pid
drained:
    la t0, last_pid
    ld t0, 0(t0)
    li t1, IMAGE_COUNT
    bne t0, t1, corrupt
    fence iorw, iorw
    call print_results
    la t0, queue_failed
    ld t0, 0(t0)
    bnez t0, failed_queue
    li t0, 0x5555
    j finish
failed_queue:
    li t0, 0x103333
    j finish

run_isolated:
    save_worker
    csrw mcounteren, zero
    # Code was copied by another hart. The acquire in wait_pid orders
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
    li a3, 0                    # no migration or preemptive switching
    call store_record
    ld ra, 64(sp)
    addi sp, sp, 192
    ret

timer_failed:
report_failed:
    j corrupt
