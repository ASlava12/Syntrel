"""Check object headers without requiring the destination platform's SDK."""
from pathlib import Path
import os
import struct
import subprocess
import sys
import tempfile

from aix_object import inspect_entry


def run(*args, fail=False):
    p = subprocess.run([sys.argv[1], *args], capture_output=True)
    if fail:
        assert p.returncode and b"E_TARGET" in p.stderr and not p.stdout, p
    else:
        assert p.returncode == 0, p
    return (p.stderr if fail else p.stdout).decode()


def check_header(name, data, symbol="syntrel_entry"):
    arm = name.endswith("-arm64")
    if name == "aix-ppc64":
        inspect_entry(data, symbol)
        return
    if name in sunos:
        assert data[7] == 6  # ELFOSABI_SOLARIS
    if name in bsd:
        assert data[7] == {"freebsd": 9, "openbsd": 12}.get(name.split("-")[0], 0)
    if name in arm32 or name == "plan9-arm" or (name in bsd and name.endswith("-arm")):
        assert data[:6] == b"\x7fELF\x01\x01"
        assert struct.unpack_from("<HH", data, 16) == (1, 40)
        flags, = struct.unpack_from("<I", data, 36)
        assert flags >> 24 == 5  # EABI5
        shoff, = struct.unpack_from("<I", data, 32)
        stride, count = struct.unpack_from("<HH", data, 46)
        for i in range(count):
            header = shoff + i * stride
            if struct.unpack_from("<I", data, header + 4)[0] == 0x70000003:
                offset, size = struct.unpack_from("<II", data, header + 16)
                attrs = data[offset:offset+size]
                assert b"aeabi\0" in attrs and b"\x06\x0a" in attrs  # v7
                assert (b"\x1c\x01" in attrs) == (name in {"linux-arm", "netbsd-arm", "freebsd-arm"})  # VFP args
                return
        raise AssertionError("missing .ARM.attributes")
    elif name in mips:
        little = name.endswith("le")
        endian = "<" if little else ">"
        assert data[:6] == b"\x7fELF\x01" + bytes([1 if little else 2])
        assert struct.unpack_from(endian + "HH", data, 16) == (1, 8)
        flags, = struct.unpack_from(endian + "I", data, 36)
        assert flags & 0xf000f000 == 0x70001000  # MIPS32r2 O32
        shoff, = struct.unpack_from(endian + "I", data, 32)
        stride, count = struct.unpack_from(endian + "HH", data, 46)
        for i in range(count):
            header = shoff + i * stride
            if struct.unpack_from(endian + "I", data, header + 4)[0] == 0x7000002a:
                offset, = struct.unpack_from(endian + "I", data, header + 16)
                assert data[offset + 7] == 3  # Val_GNU_MIPS_ABI_FP_SOFT
                return
        raise AssertionError("missing .MIPS.abiflags")
    elif name in wasm:
        assert data[:8] == b"\0asm\1\0\0\0" and b"linking" in data
    elif name.startswith("windows-"):
        machine = {"arm64": 0xaa64, "x64": 0x8664, "386": 0x14c}[name.split("-")[1]]
        assert struct.unpack_from("<H", data)[0] == machine
    elif name in bsd | sunos | plan9 | bare or name.startswith(("linux-", "android-")):
        order = ">" if name in big_endian else "<"
        wide = not name.endswith("-386")
        assert data[:6] == b"\x7fELF" + bytes([2 if wide else 1, 2 if order == ">" else 1])
        machine, flags = elf.get(name, (183 if arm else 62, 0))
        assert struct.unpack_from(order + "HH", data, 16) == (1, machine)
        actual, = struct.unpack_from(order + "I", data, 48 if wide else 36)
        if machine == 8:
            actual &= ~1  # instruction scheduling may change EF_MIPS_NOREORDER
        assert actual == flags, (name, hex(actual))
    else:
        magic, cpu, _, kind, count = struct.unpack_from("<5I", data)
        assert (magic, cpu, kind) == (0xfeedfacf, 0x100000c if arm else 0x1000007, 1)
        platform = 1 if name.startswith("macos-") else 7 if "simulator" in name else 2
        offset = 32
        for _ in range(count):
            cmd, size = struct.unpack_from("<II", data, offset)
            if cmd == 0x32:  # LC_BUILD_VERSION
                assert struct.unpack_from("<II", data, offset + 8) == (platform, (11 if platform == 1 else 15) << 16)
                return
            offset += size
        raise AssertionError(name)


rows = run("targets").splitlines()
targets = dict(line.split("\t") for line in rows)
assert len(rows) == len(targets)
has_mips = sys.argv[2] == "Mips" if len(sys.argv) > 2 else "linux-mips" in targets
mips = {"linux-mips", "linux-mipsle"} if has_mips else set()
has_arm = sys.argv[3] == "ARM" if len(sys.argv) > 3 else "linux-arm" in targets
arm32 = {"linux-arm", "android-arm"} if has_arm else set()
# e_machine and e_flags distinguish the target ABI even for integer-only code.
big_endian = {"linux-mips", "linux-mips64", "linux-ppc64", "linux-s390x"}
elf = {"linux-riscv64": (243, 5), "linux-loong64": (258, 0x43),
       "linux-ppc64le": (21, 2), "linux-ppc64": (21, 2),  # ELFv2
       "linux-386": (3, 0), "android-386": (3, 0), "linux-s390x": (22, 0),
       "linux-mips64": (8, 0x80000006), "linux-mips64le": (8, 0x80000006)}
optional = {"RISCV": {"linux-riscv64"}, "LoongArch": {"linux-loong64"},
            "PowerPC": {"linux-ppc64le", "linux-ppc64"}, "SystemZ": {"linux-s390x"}}
sunos = {"illumos-x64", "solaris-x64"}
has_wasm = "WebAssembly" in sys.argv[4:] if len(sys.argv) > 3 else "js-wasm" in targets
wasm = {"js-wasm", "wasip1-wasm"} if has_wasm else set()
extra = {"linux-386", "android-386"}
if has_mips:
    extra.update(("linux-mips64", "linux-mips64le"))
if len(sys.argv) > 3:
    for backend in sys.argv[4:]:
        if backend != "WebAssembly":
            extra.update(optional[backend])
else:
    extra.update(targets.keys() & elf.keys())
bsd = {f"{system}-{arch}" for system in ("freebsd", "netbsd", "openbsd")
       for arch in ("386", "x64", "arm64", "arm") if arch != "arm" or has_arm} | {"dragonfly-x64"}
if "linux-ppc64" in extra:
    bsd.add("openbsd-ppc64")
    big_endian.add("openbsd-ppc64")
    elf["openbsd-ppc64"] = (21, 2)
bare = {"riscv64-none", "riscv64-virt"} if "linux-riscv64" in extra else set()
if bare:
    elf["riscv64-virt"] = elf["riscv64-none"] = (243, 1)  # RVC with soft-float LP64
    bsd.add("openbsd-riscv64")
    elf["openbsd-riscv64"] = (243, 5)
elf.update({name: (3, 0) for name in bsd if name.endswith("-386")})
aix = {"aix-ppc64"} if "linux-ppc64" in extra else set()
plan9 = {"plan9-386", "plan9-x64"} | ({"plan9-arm"} if has_arm else set())
elf["plan9-386"] = (3, 0)
packed = wasm | sunos | bsd | aix | plan9
assert set(targets) == bare | packed | extra | arm32 | mips | {f"{os}-{arch}" for os in ("macos", "linux", "windows", "android", "ios-simulator")
                        for arch in ("arm64", "x64")} | {"windows-x64-gnu", "windows-arm64-gnu", "windows-386", "ios-arm64"}
source = Path(__file__).resolve().parents[2] / "examples/working/fixed_add.lsyn"
with tempfile.TemporaryDirectory() as d:
    obj = Path(d) / "add.o"
    for name, triple in targets.items():
        report = run("emit-object", source, "add", obj, name, "--report")
        data = obj.read_bytes()
        assert b"syntrel_entry" in data
        check_header(name, data)
        normalized = triple if "-unknown-" in triple else triple.replace("-linux-android", "-unknown-linux-android")
        assert report.splitlines() == [f"target\t{normalized}", "entry\tsyntrel_entry", f"object_bytes\t{len(data)}"]
        assert not run("emit-object", source, "add", obj, triple)
        assert data == obj.read_bytes()

        symbol = "syntrel_entry_as_Sum_2"
        rows = run("emit-object", source, "add", obj, name, "--report", "--export", "Sum_2").splitlines()
        named = obj.read_bytes()
        assert rows == [f"target\t{normalized}", f"entry\t{symbol}", "abi\tsyntrel_entry",
                        f"object_bytes\t{len(named)}"], (name, rows)
        assert symbol.encode() in named, name
        check_header(name, named, symbol)

    original = obj.read_bytes()
    for args in [("--stack-guard", "--stack-guard"), ("--export",), ("--export", "a", "--export", "b"), ("--report", "--report"),
                 *(("--export", value) for value in ("", "2add", "x-y", "ab.cd", "a b", "a\tb",
                                                     "a\nb", "имя", "--report"))]:
        p = subprocess.run([sys.argv[1], "emit-object", source, "add", obj, *args], capture_output=True)
        assert p.returncode and b"E_ARGUMENT" in p.stderr and not p.stdout, (args, p)
        assert obj.read_bytes() == original

    # A shift by a small literal must not change the packed ABI or pull
    # a heap-backed Int into a fixed-width computation on any target.
    shifts = Path(__file__).parent / "fixtures/fixed_shifts.lsyn"
    for name in sorted(targets):
        for function in ("frame", "chain", "compound"):
            rows = run("emit-object", shifts, function, obj, name, "--report").splitlines()
            assert "entry\tsyntrel_entry" in rows, (name, function, rows)
            assert not any(row.startswith(("runtime\t", "undefined\t")) for row in rows), (name, function, rows)
    for function in ("count", "wider"):
        report = run("emit-object", shifts, function, obj, "linux-x64", "--report")
        assert "runtime\tbigint" in report, (function, report)
    rows = run("emit-object", shifts, "count", obj, "linux-x64", "--export", "shift", "--report").splitlines()
    assert "entry\tsyntrel_entry_big_as_shift" in rows and "abi\tsyntrel_entry_big" in rows
    assert "runtime\tbigint" in rows and b"syntrel_entry_big_as_shift" in obj.read_bytes()
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, shifts)

    indices = shifts.with_name("fixed_indices.lsyn")
    for name in sorted(targets):
        for function in ("endpoints", "optional"):
            rows = run("emit-object", indices, function, obj, name, "--report").splitlines()
            assert "entry\tsyntrel_entry" in rows, (name, function, rows)
            # Hosted targets can reference platform stack probes or GOT symbols.
            assert not any(row.startswith("runtime\t") or "syntrel_big_" in row for row in rows), rows
            if name in ("riscv64-none", "riscv64-virt"):
                assert not any(row.startswith("undefined\t") for row in rows), rows
    for function in ("dynamic", "wider"):
        assert "runtime\tbigint" in run("emit-object", indices, function, obj, "linux-x64", "--report")
    for mode in ("--both", "--aot"):
        assert "1 passed" in run("test", mode, indices)

    if bare:
        name = "riscv64-none"
        assert targets[name] == "riscv64-unknown-none-elf"
        original = obj.read_bytes()
        cases = Path(d) / "bare.lsyn"
        cases.write_text("""function leaf(x: UInt[64]) -> UInt[64]:
    val n: Int = 12
    return x >> n

function middle(x: UInt[64]) -> UInt[64]:
    return leaf(x)

function page(x: UInt[64]) -> UInt[64]:
    return middle(x)

function real(x: Float[64]) -> Float[64]:
    return x

function size(data: Bytes) -> UInt[64]:
    return data.byte_length()
""")
        for fn, diagnostic in [("page", "bigint via page -> middle -> leaf"),
                               ("real", "float via real"), ("size", "blob via size")]:
            for args in [(name,), (targets[name], "--report")]:
                error = run("emit-object", cases, fn, obj, *args, fail=True)
                assert diagnostic in error, error
                assert obj.read_bytes() == original
        for bad in ("riscv32-unknown-none-elf", "riscv64-unknown-none-gnu"):
            run("emit-object", source, "add", obj, bad, fail=True)
            assert obj.read_bytes() == original

        for target in sorted(bare):
            rows = run("emit-object", source, "add", obj, target, "--stack-guard", "--export",
                       "sum", "--report").splitlines()
            meta = dict(row.split("\t") for row in rows)
            assert meta["abi"] == "syntrel_entry_stack" and meta["entry"] == "syntrel_entry_stack_as_sum"
            assert "undefined" not in meta and "runtime" not in meta
            bound = int(meta["stack_frame_bytes"])
            assert 0 < bound < 65536 and bound % 16 == 0
            reserve = int(meta["stack_reserve_bytes"])
            depth = int(meta["stack_machine_depth"])
            peak = int(meta["stack_path_bytes"])
            assert depth >= 1 and 0 < peak <= depth * bound and peak % 16 == 0
            assert reserve == peak + 2 * bound
            data = obj.read_bytes()
            # Read the actual .lang_stack word, independently of the compiler report.
            shoff, = struct.unpack_from("<Q", data, 40)
            stride, count, strings = struct.unpack_from("<HHH", data, 58)
            table, = struct.unpack_from("<Q", data, shoff + stride * strings + 24)
            windows = []
            sizes = []
            for i in range(count):
                header = shoff + stride * i
                index, = struct.unpack_from("<I", data, header)
                if data.startswith(b".stack_sizes\0", table + index):
                    flags, = struct.unpack_from("<Q", data, header + 8)
                    assert not flags & 2  # SHF_ALLOC
                    sizes.append(struct.unpack_from("<Q", data, header + 32)[0])
                if data.startswith(b".lang_stack\0", table + index):
                    offset, size = struct.unpack_from("<QQ", data, header + 24)
                    assert size == 8
                    windows.append(struct.unpack_from("<Q", data, offset)[0])
            assert windows == [bound]
            assert len(sizes) == 1 and sizes[0] >= 9
        original = obj.read_bytes()
        for target in ("linux-riscv64", "linux-x64"):
            run("emit-object", source, "add", obj, target, "--stack-guard", fail=True)
            assert obj.read_bytes() == original
        run("emit-object", cases, "page", obj, name, "--stack-guard", fail=True)
        assert obj.read_bytes() == original

        # A loop-carried function and a second caller supply three targets.
        choices = Path(d) / "choices.lsyn"
        choices.write_text("""function inc(x: UInt[64]) -> UInt[64]:
    return x + 1

function dec(x: UInt[64]) -> UInt[64]:
    return x - 1

function double(x: UInt[64]) -> UInt[64]:
    return x * 2

function apply(f: (UInt[64]) -> UInt[64] effects [], x: UInt[64]) -> UInt[64]:
    return f(x)

function boot(x: UInt[64]) -> UInt[64]:
    var f: (UInt[64]) -> UInt[64] effects [] = inc
    var i: UInt[64] = 0
    while i < x:
        if i > 5:
            f = dec
        i += 1
    return apply(f, x) + apply(double, x)
""")
        for target in sorted(bare):
            rows = run("emit-object", choices, "boot", obj, target, "--stack-guard", "--report")
            info = dict(row.split("\t") for row in rows.splitlines())
            assert "stack_unknown" not in info and int(info["stack_reserve_bytes"]) > 0
            assert int(info["stack_machine_depth"]) > 0

        mutual = Path(d) / "mutual.lsyn"
        mutual.write_text("""function left(n: UInt[64]) -> UInt[64]:
    if n == 0:
        return 0
    return right(n - 1) + 1

function right(n: UInt[64]) -> UInt[64]:
    if n == 0:
        return 0
    return left(n - 1) + 2

function boot(x: UInt[64]) -> UInt[64]:
    return left(x)
""")
        for target in sorted(bare):
            args = ("emit-object", mutual, "boot", obj, target, "--stack-guard")
            assert not run(*args)
            quiet = obj.read_bytes()
            info = dict(row.split("\t") for row in run(*args, "--report").splitlines())
            assert obj.read_bytes() == quiet
            assert info["stack_unknown"] == "recursive call"
            assert "stack_reserve_bytes" not in info and "stack_path" not in info
            chain = info["stack_unknown_path"].split(" -> ")
            assert chain[0] == "ABI" and chain[-1] in chain[1:-1], chain

        virt = "riscv64-virt"
        board = source.parents[1] / "kernel/riscv64/pages.lsyn"
        for target in (virt, targets[virt]):
            rows = run("emit-object", board, "boot", obj, target, "--report").splitlines()
            # frame() shifts UInt[64] by the constant 12, so exactly one
            # shift check is proved unnecessary. Keep the report exhaustive.
            assert rows == ["target\triscv64-virt-none-elf", "entry\tsyntrel_entry",
                            f"object_bytes\t{obj.stat().st_size}", "shift_checks_elided\t1"], rows
            data = obj.read_bytes()
            check_header(virt, data)
            # fence iorw, iorw (0x0ff0000f) on each side of both MMIO operations.
            assert data.count(struct.pack("<I", 0x0ff0000f)) >= 4
        tickets = board.with_name("tickets.lsyn")
        for target in (name, virt):
            for fn in ("take_ticket", "wait_turn", "pass_turn"):
                rows = run("emit-object", tickets, fn, obj, target, "--stack-guard", "--report").splitlines()
                assert not any(row.startswith(("runtime\t", "undefined\t")) for row in rows), rows
                assert b"__syntrel_atomic_words_v1" in obj.read_bytes()
        original = obj.read_bytes()
        for target in ("linux-riscv64", "linux-x64"):
            message = run("emit-object", tickets, "take_ticket", obj, target, fail=True)
            assert "shared atomic words require" in message and obj.read_bytes() == original
        for mode in ("jit", "run"):
            assert "shared atomic words require" in run(mode, tickets, "take_ticket", fail=True)
        ipi = board.with_name("ipi.lsyn")
        for fn in ("notify", "acknowledge"):
            run("emit-object", ipi, fn, obj, virt, "--stack-guard")
            assert obj.read_bytes().count(struct.pack("<I", 0x0ff0000f)) >= 2
        identity = board.with_name("identity.lsyn")
        run("emit-object", identity, "program", obj, virt, "--stack-guard")
        assert struct.pack("<I", 0x73) in obj.read_bytes()
        user = board.with_name("tasks.lsyn")
        reader = board.with_name("input.lsyn")
        run("emit-object", reader, "program", obj, virt, "--stack-guard")
        assert struct.pack("<I", 0x73) in obj.read_bytes()
        batch = board.with_name("buffered_input.lsyn")
        run("emit-object", batch, "program", obj, virt, "--stack-guard")
        assert struct.pack("<I", 0x73) in obj.read_bytes()
        run("emit-object", user, "console_input", obj, virt, "--stack-guard")
        assert obj.read_bytes().count(struct.pack("<I", 0x0ff0000f)) >= 4
        run("emit-object", user, "work", obj, virt, "--stack-guard")
        assert struct.pack("<I", 0x73) in obj.read_bytes()  # ecall
        timer = board.with_name("timer.lsyn")
        rows = run("emit-object", timer, "tick", obj, virt, "--report").splitlines()
        assert "entry\tsyntrel_entry" in rows
        assert not any(row.startswith(("runtime\t", "undefined\t")) for row in rows)
        original = obj.read_bytes()
        for target in (name, targets[name], "linux-riscv64", "linux-x64"):
            for fn in ("notify", "acknowledge"):
                error = run("emit-object", ipi, fn, obj, target, fail=True)
                assert "requires riscv64-virt" in error and obj.read_bytes() == original
            for device_source, fn in ((reader, "program"), (batch, "program"), (user, "console_input")):
                error = run("emit-object", device_source, fn, obj, target, fail=True)
                assert "requires riscv64-virt" in error and obj.read_bytes() == original
            error = run("emit-object", identity, "program", obj, target, fail=True)
            assert "requires riscv64-virt" in error and obj.read_bytes() == original
            error = run("emit-object", user, "work", obj, target, fail=True)
            assert "requires riscv64-virt" in error and obj.read_bytes() == original
            error = run("emit-object", timer, "tick", obj, target, fail=True)
            assert "requires riscv64-virt" in error and obj.read_bytes() == original
            error = run("emit-object", board, "boot", obj, target, fail=True)
            assert "requires riscv64-virt" in error and obj.read_bytes() == original
        for mode in ("jit", "run"):
            assert "requires riscv64-virt" in run(mode, ipi, "notify", "1", "2", fail=True)
            assert "requires riscv64-virt" in run(mode, ipi, "acknowledge", fail=True)
            assert "requires riscv64-virt" in run(mode, batch, "program", fail=True)
            assert "requires riscv64-virt" in run(mode, reader, "program", fail=True)
            assert "requires riscv64-virt" in run(mode, user, "console_input", "1", "1", "5", "7", fail=True)
            assert "requires riscv64-virt" in run(mode, identity, "program", fail=True)
            assert "requires riscv64-virt" in run(mode, user, "work", "17", "5", fail=True)
            assert "requires riscv64-virt" in run(mode, timer, "tick", "0", "0", fail=True)
            assert "requires riscv64-virt" in run(mode, board, "boot", "339968", fail=True)
        for fn in ("page", "real", "size"):
            assert "cannot use runtime" in run("emit-object", cases, fn, obj, virt, fail=True)
            assert obj.read_bytes() == original
        # The pure calculation remains portable even with the driver in the file.
        run("emit-object", board, "frame", obj, name)
        for text, code in [
            ("from std import riscv_virt\nfunction f() -> Bool:\n"
             "    effects []\n    return riscv_virt.user_put_byte(65)\n", b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> Bool:\n"
             "    requires riscv_virt.user_put_byte(65)\n    return true\n", b"E_EFFECT"),
            (reader.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            (batch.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> UInt[64]:\n"
             "    return riscv_virt.read_batch(7)\n", b"E_VISIBILITY"),
            (reader.read_text().replace("user_try_read_byte", "try_read_byte").replace(
                "effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> UInt[8]:\n"
             "    return riscv_virt.receive()\n", b"E_VISIBILITY"),
            (identity.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> UInt[64]:\n"
             "    requires riscv_virt.process_id() > 0\n    return 0\n", b"E_EFFECT"),
            (board.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import atomic\nfunction f() -> UInt[64]:\n"
             "    return atomic.word(64).load()\n", b"E_LITERAL"),
            ("from std import atomic\nfunction f() -> UInt[64]:\n"
             "    return atomic.named::[UInt[64]]().load()\n", b"E_TYPE"),
            ("from std import atomic\nenum Counter:\n    Tag\nfunction f() -> UInt[64]:\n"
             "    return atomic.named::[Counter](64).load()\n", b"E_LITERAL"),
            ("from std import atomic\nstruct Counter[T]:\n    n: T\nfunction f() -> UInt[64]:\n"
             "    return atomic.named::[Counter[Bool]]().load()\n", b"E_TYPE"),
            (tickets.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import atomic\nfunction f() -> UInt[64]:\n"
             "    requires atomic.word(0).load() == 0\n    return 0\n", b"E_EFFECT"),
            ("from std import atomic\nfunction f() -> UInt[64]:\n"
             "    return atomic.read_word(0)\n", b"E_VISIBILITY"),
            (ipi.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> Unit:\n"
             "    effects []\n    riscv_virt.clear_ipi()\n", b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> Unit:\n"
             "    effects [io]\n    return riscv_virt.raise_ipi(1)\n", b"E_VISIBILITY"),
            (timer.read_text().replace("effects [io]", "effects []"), b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> UInt[64]:\n"
             "    requires riscv_virt.ticks() > 0\n    return 0\n", b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> Unit:\n"
             "    effects []\n    riscv_virt.set_timer(0)\n", b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> UInt[8]:\n"
             "    requires riscv_virt.put_byte(1)\n    return 0\n", b"E_EFFECT"),
            ("from std import riscv_virt\nfunction f() -> UInt[8]:\n    return riscv_virt.line_status()\n",
             b"E_VISIBILITY"),
            ("from std import riscv_virt\nfunction f() -> Unit:\n    return riscv_virt.transmit(65)\n",
             b"E_VISIBILITY"),
        ]:
            cases.write_text(text)
            p = subprocess.run([sys.argv[1], "check", cases], capture_output=True)
            assert p.returncode and code in p.stderr, p

    fixture = Path(d) / "sample.lsyn"
    fixture.write_text("function size(data: Bytes) -> UInt[64]:\n    return data.byte_length()\n")
    for name in packed | extra | arm32 | mips:
        report = run("emit-object", fixture, "size", obj, name, "--report")
        assert "runtime\tblob\n" in report
        if name in aix:
            assert "undefined\t.syntrel_blob_context_create_v2" in report.splitlines()
            inspect_entry(obj.read_bytes(), "syntrel_entry_values")
    for name, prefix in [("ios-arm64", "_"), ("windows-x64", ""), ("android-arm64", "")]:
        rows = run("emit-object", fixture, "size", obj, name, "--report").splitlines()
        assert "entry\tsyntrel_entry_values" in rows and "runtime\tblob" in rows
        assert f"undefined\t{prefix}syntrel_blob_context_create_v2" in rows
    # Packed tasks must retain O32 soft float and the correct byte order.
    trial = Path(__file__).parent / "fixtures/task_borrow.lsyn"
    for name in mips:
        rows = run("emit-object", trial, "trial", obj, name, "--report").splitlines()
        assert {"entry\tsyntrel_entry_values", "runtime\tblob", "runtime\ttasks",
                "undefined\tsyntrel_tasks_managed"} <= set(rows)
        check_header(name, obj.read_bytes())
    fixture.write_text("function pass_float(x: Float[64]) -> Float[64]:\n    return x\n")
    for name in mips:
        rows = run("emit-object", fixture, "pass_float", obj, name, "--report").splitlines()
        assert "runtime\tfloat" in rows and "entry\tsyntrel_entry" in rows
        assert {"undefined\tsyntrel_float_enter", "undefined\tsyntrel_float_leave"} <= set(rows)
        check_header(name, obj.read_bytes())
    probe = source.parents[1] / "edge/http/websocket/portable.lsyn"
    rows = run("emit-object", probe, "inspect", obj, "linux-x64", "--export", "ws", "--report").splitlines()
    assert "entry\tsyntrel_entry_lists_as_ws" in rows and "abi\tsyntrel_entry_lists" in rows
    assert b"syntrel_entry_lists_as_ws" in obj.read_bytes()
    for name in sorted(packed | mips):
        rows = run("emit-object", probe, "inspect", obj, name, "--report").splitlines()
        assert "entry\tsyntrel_entry_lists" in rows
        if name in aix:
            inspect_entry(obj.read_bytes(), "syntrel_entry_lists")
        assert {line for line in rows if line.startswith("runtime\t")} == {
            "runtime\tblob", "runtime\tlist"}
    fixture.write_text("@entry\nfunction main() -> ExitStatus:\n    return ExitStatus(0)\n")
    rows = run("emit-entry", fixture, obj, "--export", "launch", "--report").splitlines()
    assert "entry\tsyntrel_entry_as_launch" in rows and "abi\tsyntrel_entry" in rows
    assert b"syntrel_entry_as_launch" in obj.read_bytes()
    assert "entry\tsyntrel_entry\n" in run("emit-entry", fixture, obj, "ios-arm64", "--report")
    for name in sorted(packed | extra):
        assert "entry\tsyntrel_entry\n" in run("emit-entry", fixture, obj, name, "--report")
        check_header(name, obj.read_bytes())
    original = obj.read_bytes()
    for bad in ("x86_64-unknown-plan9-gnux32", "aarch64-unknown-plan9", "armv7-unknown-plan9-eabihf",
                "powerpc-ibm-aix7.2.0.0", "powerpc64le-ibm-aix7.2.0.0", "powerpc64-ibm-aix7.2.0.0-elf",
                "x86_64-unknown-solaris-gnux32", "aarch64-unknown-solaris2.11",
                "x86_64-unknown-illumos", "x86_64-unknown-freebsd-gnux32", "armv7-unknown-netbsd-eabi",
                "powerpc64le-unknown-openbsd", "aarch64-unknown-dragonfly", "mips64-unknown-linux-gnuabin32", "s390x-unknown-linux-gnux32",
                "i386-unknown-linux-gnu", "riscv64-unknown-linux-android24", "loongarch64-unknown-linux-gnux32",
                "powerpc64-unknown-linux-gnu", "riscv32-unknown-linux-gnu", "armv7-unknown-linux-gnueabi", "armv7m-unknown-linux-gnueabihf", "x86_64-unknown-linux-gnux32", "i686-pc-windows-msvc", "x86_64-apple-ios15.0", "wasm64-unknown-unknown", "wasm32-unknown-emscripten"):
        run("emit-entry", fixture, obj, bad, "--report", fail=True)
        assert original == obj.read_bytes()

    # Process metadata and the patched stack frame word use target byte order.
    tcp = Path(__file__).resolve().parent / "fixtures/tcp_echo.lsyn"
    for name in sorted((packed | bare) - {"openbsd-x64"}):
        run("emit-process", tcp, obj, name, fail=True)
        run("build", "--target", name, tcp, obj, fail=True)
        assert obj.read_bytes() == original
    for name in sorted(extra | arm32 | mips | {"openbsd-x64", "linux-x64", "linux-arm64", "android-x64", "android-arm64"}):
        assert not run("emit-process", tcp, obj, name)
        data = obj.read_bytes()
        assert b"syntrel_process_entry" in data and b"syntrel_tcp" in data
        assert data[:4] == b"\x7fELF"
        if name in extra | bsd:
            check_header(name, data)
        order = ">" if name in big_endian else "<"
        wide = name not in arm32 | mips | {"linux-386", "android-386"}
        assert data[4:6] == bytes([2 if wide else 1, 2 if order == ">" else 1])
        word = order + ("Q" if wide else "I")
        shoff, = struct.unpack_from(word, data, 40 if wide else 32)
        stride, count, strings = struct.unpack_from(order + "HHH", data, 58 if wide else 46)
        file_offset = 24 if wide else 16
        names, = struct.unpack_from(word, data, shoff + strings * stride + file_offset)
        for i in range(count):
            pos = shoff + i * stride
            at, = struct.unpack_from(order + "I", data, pos)
            if data.startswith(b".lang_stack\0", names + at):
                offset, = struct.unpack_from(word, data, pos + file_offset)
                window, = struct.unpack_from(order + "Q", data, offset)
                assert 0 < window < 2**32
                break
        else:
            raise AssertionError("missing stack window")

    tasks = tcp.with_name("portable_tasks.lsyn")
    for name in sorted(n for n in targets if n.startswith("windows-")):
        assert not run("emit-process", tcp, obj, name)
        check_header(name, obj.read_bytes())
        assert b"syntrel_tcp_" in obj.read_bytes()
        assert not run("emit-process", tasks, obj, name)
        data = obj.read_bytes()
        check_header(name, data)
        assert b"syntrel_process_entry" in data and b"syntrel_tasks_managed" in data
        # COFF stores long section names as offsets into the string table.
        sections, _, table, symbols, optional_size = struct.unpack_from("<HIIIH", data, 2)
        strings = table + 18 * symbols
        for i in range(sections):
            pos = 20 + optional_size + i * 40
            label = data[pos:pos + 8].rstrip(b"\0")
            if label.startswith(b"/") and data.startswith(b".lang_stack\0", strings + int(label[1:])):
                size, offset = struct.unpack_from("<II", data, pos + 16)
                assert size == 8 and 0 < struct.unpack_from("<Q", data, offset)[0] < 2**32
                break
        else:
            raise AssertionError("missing COFF stack window")

    fixture.write_text("""@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    assert files.append_bytes(args[0], b"x", 0)?
    assert files.replace_bytes(args[0], [b"y"], 1, b"x")?
    return Ok(ExitStatus(0))
""")
    for name in ("windows-386", "windows-x64", "windows-arm64"):
        assert not run("emit-process", tasks.with_name("portable_files.lsyn"), obj, name)
        data = obj.read_bytes()
        check_header(name, data)
        for symbol in (b"syntrel_files_read_at", b"syntrel_files_write_blocks", b"syntrel_stdin_begin_timed",
                       b"syntrel_files_group_masked", b"syntrel_stream_pull"):
            assert symbol in data, (name, symbol)
        assert b"syntrel_tcp_" not in data
        assert not run("emit-process", fixture, obj, name)
        data = obj.read_bytes()
        check_header(name, data)
        assert b"syntrel_files_append" in data and b"syntrel_files_commit_blocks" in data

    previous = obj.read_bytes()
    run("build", "--target", "windows-x64", "--output-timeout-ms", "1", tasks, obj, fail=True)
    assert obj.read_bytes() == previous
    for name in ("linux-unknown", "ios-arm64"):
        run("build", "--target", name, tcp, obj, fail=True)
        assert obj.read_bytes() == previous

    # Host PATH is deliberately empty. A missing linker must not replace the previous executable.
    missing = subprocess.run([str(Path(sys.argv[1]).resolve()), "build", "--target", "linux-x64",
                              tcp, obj], env={**os.environ, "PATH": d}, capture_output=True)
    assert missing.returncode == 1 and b"E_TOOLCHAIN" in missing.stderr and b"zig" in missing.stderr, missing
    assert obj.read_bytes() == previous
    for root in ("", d):
        missing = subprocess.run([sys.argv[1], "build", "--target", "openbsd-x64", tcp, obj],
                                 env={**os.environ, "OPENBSD_SYSROOT": root}, capture_output=True)
        assert missing.returncode == 1 and b"E_TOOLCHAIN" in missing.stderr, missing
        assert b"OPENBSD_SYSROOT" in missing.stderr and obj.read_bytes() == previous
    for name in sorted(n for n in targets if n.startswith("android-")):
        env = {**os.environ, "PATH": d, "ANDROID_NDK_ROOT": "", "ANDROID_NDK_HOME": ""}
        missing = subprocess.run([str(Path(sys.argv[1]).resolve()), "build", "--target", name, tcp, obj],
                                 env=env, capture_output=True)
        assert missing.returncode == 1 and b"E_TOOLCHAIN" in missing.stderr, missing
        assert b"android" in missing.stderr and b"24-clang++" in missing.stderr
        assert obj.read_bytes() == previous
    for name in mips | arm32 | {"android-386", "linux-386"}:
        p = subprocess.run([sys.argv[1], "emit-process", "--blob-bytes", "2147483647",
                            tcp, obj, name], capture_output=True)
        assert p.returncode == 1 and b"E_LIMIT" in p.stderr and obj.read_bytes() == previous, p

    if os.name == "posix":
        # A failing linker may already have written a partial output.
        tool = Path(d) / "zig"
        tool.write_text("""#!/bin/sh
while [ "$#" -gt 0 ]; do
    if [ "$1" = "-o" ]; then
        printf partial > "$2"
        echo 'cross-link test error' >&2
        exit 7
    fi
    shift
done
exit 8
""")
        tool.chmod(0o700)
        # An invalid explicit NDK must not fall through to a compiler on PATH.
        android = Path(d) / "i686-linux-android24-clang++"
        android.symlink_to(tool)
        for root, expected in ((d, b"E_TOOLCHAIN"), ("", b"E_LINK")):
            env = {**os.environ, "PATH": d, "ANDROID_NDK_ROOT": "", "ANDROID_NDK_HOME": root}
            failed = subprocess.run([str(Path(sys.argv[1]).resolve()), "build", "--target", "android-386",
                                     tcp, obj], env=env, capture_output=True)
            assert failed.returncode == 1 and expected in failed.stderr, failed
            assert obj.read_bytes() == previous and not list(Path(d).glob(".syntrel-link*"))
        failed = subprocess.run([str(Path(sys.argv[1]).resolve()), "build", "--target", "linux-x64",
                                 tcp, obj], env={**os.environ, "PATH": d}, capture_output=True)
        assert failed.returncode == 1 and b"E_LINK" in failed.stderr, failed
        assert b"cross-link test error" in failed.stderr and obj.read_bytes() == previous
        assert not list(Path(d).glob(".syntrel-link*"))
