"""Run generated a.out images up to Plan 9 exits using Python Unicorn 2."""
from pathlib import Path
import struct
import sys
import unicorn as u
from unicorn import arm_const as arm, x86_const as x86


def run(image):
    magic, size, data, bss, symbols, pc, sp, lines = struct.unpack_from(">8I", image)
    assert (data, bss, symbols, sp, lines) == (0, 0, 0, 0, 0)
    width = 4
    if magic == 0x8a97:
        machine = u.Uc(u.UC_ARCH_X86, u.UC_MODE_64)
        stack, number = x86.UC_X86_REG_RSP, x86.UC_X86_REG_RBP
        width = 8
        assert pc == 0x200028 and struct.unpack_from(">Q", image, 32)[0] == pc
    elif magic == 0x1eb:
        machine = u.Uc(u.UC_ARCH_X86, u.UC_MODE_32)
        stack, number = x86.UC_X86_REG_ESP, x86.UC_X86_REG_EAX
        assert pc == 0x1020
    else:
        assert magic == 0x647 and pc == 0x1020
        machine = u.Uc(u.UC_ARCH_ARM, u.UC_MODE_ARM)
        stack, number = arm.UC_ARM_REG_SP, arm.UC_ARM_REG_R0
    base = pc & ~4095
    assert len(image) == pc - base + size
    machine.mem_map(base, (len(image) + 4095) & ~4095, u.UC_PROT_READ | u.UC_PROT_EXEC)
    machine.mem_write(base, image)
    machine.mem_map(0x70000000, 0x10000, u.UC_PROT_READ | u.UC_PROT_WRITE)
    machine.reg_write(stack, 0x7000fffc)
    statuses = []

    def exits(cpu, *args):
        if width == 4:
            assert args[0] == (2 if magic == 0x647 else 64)
        assert cpu.reg_read(number) == 8
        address = int.from_bytes(cpu.mem_read(cpu.reg_read(stack) + width, width), "little")
        value = bytearray()
        for i in range(64):
            ch = cpu.mem_read(address + i, 1)[0]
            if not ch:
                statuses.append(value.decode())
                break
            value.append(ch)
        cpu.emu_stop()

    if width == 8:
        machine.hook_add(u.UC_HOOK_INSN, exits, None, 1, 0, x86.UC_X86_INS_SYSCALL)
    else:
        machine.hook_add(u.UC_HOOK_INTR, exits)
    machine.emu_start(pc, base + len(image), count=100000)
    assert len(statuses) == 1
    return statuses[0]


if __name__ == "__main__":
    for name in sys.argv[1:]:
        print(name, repr(run(Path(name).read_bytes())))
