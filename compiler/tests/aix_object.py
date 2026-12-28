"""Inspect the two-section LLVM XCOFF64 fixtures used by the packed ABI tests."""
import struct


def inspect_entry(data, entry):
    magic, count, _, symbols, optional, _, nsyms = struct.unpack_from(">HHIQHHI", data)
    assert (magic, count, optional) == (0x01F7, 2, 0)
    strings = symbols + 18 * nsyms

    def symbol(index):
        assert index < nsyms
        value, offset, section, _, storage, _ = struct.unpack_from(">QIhHBB", data, symbols + index * 18)
        name = data[strings + offset:data.index(b"\0", strings + offset)]
        return name, value, section, storage

    def section(index, expected):
        name, _, address, size, raw, reloc, _, nreloc, _, flags = struct.unpack_from(
            ">8sQQQQQQIII", data, 24 + 72 * (index - 1))
        assert name.rstrip(b"\0") == expected and raw + size <= len(data)
        records = []
        for i in range(nreloc):
            pos, target, bits, kind = struct.unpack_from(">QIBB", data, reloc + 14 * i)
            assert address <= pos < address + size
            records.append((pos - address, symbol(target), bits, kind))
        return address, data[raw:raw + size], records, flags

    start, code, calls, text_flags = section(1, b".text")
    base, descriptors, refs, data_flags = section(2, b".data")
    assert start == 0 and text_flags == 0x20 and data_flags == 0x40
    exports = {}
    i = 0
    while i < nsyms:
        name, value, number, storage = symbol(i)
        if storage == 2:  # C_EXT
            exports[name] = (value, number)
        i += 1 + data[symbols + i * 18 + 17]
    entry = entry.encode()
    pc, number = exports[b"." + entry]
    assert number == 1 and pc < len(code)
    descriptor, number = exports[entry]
    pos = descriptor - base
    assert number == 2 and 0 <= pos <= len(descriptors) - 24
    # The descriptor's first two words carry 64-bit R_POS relocations.
    pointers = {p: target[0] for p, target, bits, kind in refs if (bits, kind) == (63, 0)}
    assert pointers[pos] == b"." + entry and pointers[pos + 8] == b"TOC"
    return pc, code, calls
