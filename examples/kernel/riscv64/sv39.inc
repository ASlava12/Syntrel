# 96-byte caller frame: root/code/data/stack addresses, six descriptors,
# step count and saved ra. a7 is the trusted stack floor. s1: root -> leaf.
.macro prepare_descriptors
    # Prepend the virtual bounds to the four physical addresses. Preserve
    # the caller's result offsets and 16-byte stack alignment.
    addi sp, sp, -16
    li t0, USER_BOTTOM
    sd t0, 0(sp)
    li t0, USER_TOP
    sd t0, 8(sp)
    mv a0, sp
    li a1, 48
    addi a2, sp, 48
    li a3, 48
    li a4, 65536
    li a5, 16
    addi a6, sp, 96
    call syntrel_entry_stack_as_descriptors
    addi sp, sp, 16
    bnez a0, protection_failed
    .irp offset,32,40,48,56,64,72
    ld t0, \offset(sp)
    beqz t0, protection_failed
    .endr
    # VA [0x80000000, 0x80200000) uses root index 2, middle index 0.
    ld t0, 40(sp)
    sd t0, 16(s1)
    li t1, 4096
    add s1, s1, t1
    ld t0, 48(sp)
    sd t0, 0(s1)
    add s1, s1, t1
.endm

# s1 is the last-level table. Only aligned, disjoint ranges in one window.
map_pages:
    li t0, 0x80000000
    bltu a0, t0, protection_failed
    li t0, 0x80200000
    bgtu a1, t0, protection_failed
    bgeu a0, a1, protection_failed
    or t0, a0, a1
    li t1, 4095
    and t0, t0, t1
    bnez t0, protection_failed
    li t0, 4096
map_next:
    srli t1, a0, 12
    andi t1, t1, 511
    slli t1, t1, 3
    add t1, s1, t1
    ld t2, 0(t1)
    bnez t2, protection_failed
    sd a2, 0(t1)
    addi a2, a2, 1024
    add a0, a0, t0
    bltu a0, a1, map_next
    ret
