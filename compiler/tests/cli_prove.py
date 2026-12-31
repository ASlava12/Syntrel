"""Contract proofs must cover every order class or the complete finite domain."""
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
clamp = """function clamp(value: Int, low: Int, high: Int) -> Int:
    requires low <= high
    ensures low <= result and result <= high
    if value < low:
        return low
    if value > high:
        return high
    return value
"""
huge = 10**55 + 7

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "contracts.lsyn"

    def check(code, name, expected, detail=""):
        src.write_text(code)
        p = subprocess.run([cli, "prove", src, name], capture_output=True, text=True,
                           cwd=work, timeout=20)
        if expected == "PROVED":
            assert p.returncode == 0 and not p.stderr and p.stdout.startswith("PROVED:"), (code, p)
        else:
            assert p.returncode == 1 and not p.stdout and f"error[{expected}]" in p.stderr, (code, p)
        assert detail in p.stdout + p.stderr, (code, p)
        assert list(Path(work).iterdir()) == [src]
        assert src.read_text() == code
        return p.stderr

    def field_error(code, name, field, reason, related=None):
        message = check(code, name, "E_PROOF_UNKNOWN", reason)
        assert f"not proved: {name}.{field}:" in message, message
        def location(member):
            line = next(i for i, text in enumerate(code.splitlines(), 1)
                        if text.startswith(f"    {member}:"))
            return f"{src}:{line}:5"
        assert f"here: {location(field.split('.')[-1])}" in message, message
        if related:
            label, member = related
            assert f"{label}: {location(member)}" in message, message
        assert "<prove:" not in message and "verify_header" not in message, message

    coap = (Path(__file__).resolve().parents[2] / "examples/edge/src/coap.lsyn").read_text()
    schema = coap[coap.index("@derive(BinaryHeader)"):coap.index("public struct Peer:")]
    check(schema.replace("0xff", "0xf0"), "Packet", "PROVED", "boundary marker")
    field_error(schema.replace("0xff", "0xef"), "Packet", "fields", "reserved high nibble",
                ("first extension tag of Field", "delta"))
    field_error(schema.replace("@length(tkl)", "@length(length)"), "Packet", "token",
                "requires @length(tkl)", ("expected length field", "tkl"))
    field_error("""@derive(BinaryHeader)
struct Nested:
    code: UInt[8]
    @length(UInt[64])
    title: Text

@derive(BinaryHeader)
struct Container:
    details: Nested
""", "Container", "details.title", "automatic length prefix")

    nested = (Path(__file__).resolve().parents[2] / "examples/protocol/header_nested.lsyn").read_text()
    check(nested, "packet", "PROVED", "list bounds")
    check(nested.replace("== 17 +", "== 18 +"), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(nested.replace("== Ok(None)", "== Err(EnvelopeReadError.TooLarge)", 1),
          "packet", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(nested.replace("<= 255", "<= 256"), "packet", "E_PROOF_UNKNOWN")
    base = nested.split("function packet(")[0]
    # Exercise the schema recognizer independently of the example names,
    # including a conditional record after an empty list.
    alternate = (base.replace("Envelope", "Frame").replace("Meta", "Prefix").replace("Item", "Label")
                 .replace("meta", "head").replace("UInt[6]", "UInt[7]").replace("UInt[2]", "UInt[1]")
                 .replace("head.n, 3", "head.n, 0").replace("WIDTH + 1", "5")
                 .replace('b"I"', r'b"\xff"').replace("    total:", "    @little_endian\n    total:"))
    check(alternate, "Frame", "PROVED", "8 bytes + payload + bounded record list")
    check(base.replace('b"I"', r'b"\x00"').replace("meta.n, 3", "meta.n, 2"),
          "Envelope", "PROVED", "shared count")
    for unsupported in (base.replace("UInt[6]", "UInt[5]").replace("UInt[2]", "UInt[3]"),
                        base.replace("meta.n, 3", "meta.flags, 3"), base.replace('b"I"', 'b"XY"'),
                        base.replace("UInt[8])", "UInt[16])")):
        check(unsupported, "Envelope", "E_PROOF_UNKNOWN")
    # The internal cursor helper must neither shadow a constructor nor
    # resolve to a user function that happens to have its temporary name.
    check(base.replace("Item", "proof_record_end"), "Envelope", "PROVED", "shared count")
    check(base + "\nfunction proof_record_end() -> Int:\n    return 0\n",
          "Envelope", "PROVED", "shared count")
    # Before the first record, either the fixed metadata or data is short.
    for condition in [f"data.byte_length() == {i}" for i in range(6)] + [
            "data.byte_length() >= 6\n    requires data.byte_length() < 6 + ((data[2] & 3) as UInt[64])"]:
        check(base + f"""function incomplete(data: Bytes) -> Bytes:
    requires {condition}
    ensures result == data
    assert scan_Envelope(data) == Ok(None)
    return data
""", "incomplete", "PROVED")

    # All six flag bits are free. The first bad signature can follow
    # zero to three independent, variable-width records.
    for count in range(4):
        items = []
        pos = str(6 + count)
        prefix = base + f"""function scan_input(data: Bytes) -> Bytes:
    requires data.byte_length() >= {pos}
    requires (data[2] & 3) == {count}
"""
        for index in range(count + (count == 3)):
            damaged = prefix + f"""    requires data.byte_length() > {pos}
    requires data[{pos}] != 73
    ensures result == data
    assert scan_Envelope(data) == Err(EnvelopeReadError.BadMagic)
    return data
"""
            check(damaged, "scan_input", "PROVED")
            if index == 0:
                check(damaged.replace(f"data[{pos}] != 73", f'data[{pos}:{pos} + 1] != b"I"')
                      .replace("(data[2] & 3)", "data[2]"), "scan_input", "PROVED")
            # Stop before the signature, before the length or inside the name.
            complete = prefix + f"""    requires data.byte_length() >= {pos} + 2
    requires data[{pos}] == 73
"""
            start = pos + " + 2"
            end = f"{start} + (data[{pos} + 1] as UInt[64])"
            for cut in (prefix + f"    requires data.byte_length() == {pos}",
                        prefix + f"    requires data.byte_length() == {pos} + 1\n    requires data[{pos}] == 73",
                        complete + f"    requires data.byte_length() < {end}"):
                check(cut + """
    ensures result == data
    assert scan_Envelope(data) == Ok(None)
    return data
""", "scan_input", "PROVED")
            items.append(f"Item(data[{start}:{end}])")
            prefix, pos = complete, end

        extra = f"Some({items.pop()})" if count == 3 else "None"
        success = prefix + f"""    requires data.byte_length() >= {pos}
    ensures result == data
    val total = data.read_be_at::[UInt[16]](0).value_or(0)
    val flags = (data[2] >> 2).try_as::[UInt[6]]().ok().value_or(0)
    val meta = Meta(flags, {count}, data[3:6].to_array(3).value_or(array.fill(0)))
    val expected = Envelope(total, meta, data[6:{6 + count}], [{", ".join(items)}], {extra})
    assert scan_Envelope(data) == Ok(Some((expected, {pos})))
    return data
"""
        check(success, "scan_input", "PROVED")

    # The middle requirement has two true paths. A later one-path
    # requirement must keep both signs reachable with their own bounds.
    split_size = """function split_size(data: Bytes) -> Bytes:
    requires data.byte_length() <= 2
    requires data.byte_length() != 1
    requires data.byte_length() < 3
    ensures result.byte_length() != 1
    return data
"""
    check(split_size, "split_size", "PROVED")
    for excluded in (0, 2):
        check(split_size.replace("result.byte_length() != 1", f"result.byte_length() != {excluded}"),
              "split_size", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    cells = r"""function first(data: Bytes) -> Bytes:
    requires data.byte_length() >= 2
    requires data[0:1] != b"\xff"
    ensures result[0] != 255
    return data

function separate(data: Bytes, other: Bytes) -> Bytes:
    requires data.byte_length() >= 2
    requires other.byte_length() >= 1
    requires data[0:1] != b"\xff"
    ensures other[0] != 255
    return data

function paths(data: Bytes) -> Bytes:
    requires data.byte_length() >= 2
    ensures result == data
    if (data[0] & 3) == 1:
        assert (data[0] & 3) == 1
    else:
        assert (data[0] & 3) != 1
    return data

function high(data: Bytes) -> Bytes:
    requires data.byte_length() >= 1
    requires (data[0] & 3) == 3
    ensures result[0] == 3
    return data
"""
    for name in ("first", "paths"):
        check(cells, name, "PROVED")
    for name in ("separate", "high"):
        check(cells, name, "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(cells.replace("result[0] != 255", "result[1] != 255"), "first", "E_PROOF_UNKNOWN")
    check(cells.replace("assert (data[0] & 3) != 1", "assert (data[0] & 3) == 1"),
          "paths", "E_COUNTEREXAMPLE", "E_ASSERT")

    # The other three counter values omit the conditional record.
    for n in range(3):
        names = "ab"[:n]
        width = 6 + n + 2 * len(names)
        sizes = "".join(f" + {x}.byte_length()" for x in names)
        params = "".join(f", {x}: Bytes" for x in names)
        items = ", ".join(f"Item({x})" for x in names)
        req = "".join(f"    requires {x}.byte_length() <= 255\n" for x in names)
        s = f'''function packet(flags: UInt[6], code: Array[UInt[8], 3], data: Bytes, body: Bytes{params}) -> Bytes:
{req}    requires data.byte_length() == {n}
    requires body.byte_length() <= {65535-width}{sizes.replace('+','-')}
    ensures result.byte_length() == {width}{sizes} + body.byte_length()
    val meta = Meta(flags, {n}, code)
    val items: List[Item] = [{items}]
    val extra: Option[Item] = None
    val raw = frame_Envelope(body, meta, data, items, extra).value_or(b"")
    val end = raw.byte_length()
    val total = end.try_as::[UInt[16]]().ok().value_or(0)
    val msg = Envelope(total, meta, data, items, extra)
    assert scan_frame_Envelope(raw + b"!", 0, body.byte_length()) == Ok(Some((msg, body, end)))
    if body.byte_length() > 0:
        assert scan_frame_Envelope(raw[:end - 1]) == Ok(None)
        assert scan_frame_Envelope(raw, 0, body.byte_length() - 1) == Err(EnvelopeReadError.TooLarge)
    return raw
'''
        check(base + s, "packet", "PROVED")
    snapshots = base + """function records(a: Bytes, b: Bytes) -> Bytes:
    ensures result == b
    var items = [Item(a)]
    val old = items
    items.append(Item(b))
    assert old.length() == 1
    assert old[0].name == a
    assert items.length() == 2
    return items[1].name

function reject(a: Bytes) -> Bytes:
    ensures result == a
    val meta = Meta(0, 2, Array(0, 0, 0))
    val item = Item(a)
    assert encode_Envelope(Envelope(0, meta, b"aa", [item], None)) == None
    assert encode_Envelope(Envelope(0, meta, b"aa", [item, item, item], None)) == None
    assert encode_Envelope(Envelope(0, meta, b"a", [item, item], None)) == None
    return a

function too_long(a: Bytes) -> Bytes:
    requires a.byte_length() > 255
    ensures result == a
    val meta = Meta(0, 2, Array(0, 0, 0))
    assert encode_Envelope(Envelope(0, meta, b"aa", [Item(b""), Item(a)], None)) == None
    return a

function parts(a: Bytes, b: Bytes) -> Bytes:
    requires a.byte_length() <= 255
    requires b.byte_length() <= 255
    ensures result.byte_length() == a.byte_length() + b.byte_length()
    ensures result[:a.byte_length()] == a
    ensures result[a.byte_length():] == b
    var items: List[Bytes] = []
    items.append(a)
    items.append(b)
    return b"".join(items)
"""
    for name in ("records", "reject", "too_long", "parts"):
        check(snapshots, name, "PROVED")
    check(snapshots.replace("items[1]", "items[2]"), "records", "E_COUNTEREXAMPLE", "E_INDEX")
    check(snapshots.replace("old.length() == 1", "old.length() == 2"),
          "records", "E_COUNTEREXAMPLE", "E_ASSERT")

    folded = """enum Body:
    Empty
    Number(value: UInt[16])
    Other(data: Bytes)

@derive(BinaryHeader)
struct Row:
    tag: UInt[8]
    @switch(tag, 1: Empty, 3: Number, _: Other)
    @length(UInt[8])
    body: Body

@derive(BinaryHeader)
struct Meta:
    @little_endian
    key: UInt[16]

@derive(BinaryHeader)
struct Table:
    @rest
    rows: List[Row]

@derive(BinaryHeader)
struct Packet:
    meta: Meta
    @rest
    rows: List[Row]
"""
    check(folded, "Table", "PROVED", "strict progress")
    check(folded, "Packet", "PROVED", "2 prefix bytes + tagged record list")
    check(folded.replace("UInt[8])", "UInt[64])"), "Table", "E_PROOF_UNKNOWN")
    check(folded.replace("struct Row:", '@magic(b"X")\nstruct Row:'), "Table", "E_PROOF_UNKNOWN")

    consecutive = """@derive(BinaryHeader)
struct Row:
    timestamp: UInt[32]
    @little_endian
    value: Int[16]

@derive(BinaryHeader)
struct Table:
    @length(UInt[8])
    title: Text
    @count(UInt[16])
    entries: List[Row]
    @count(UInt[8])
    tags: List[UInt[16]]
"""
    check(consecutive, "Table", "PROVED", "independent list offsets")
    fixed = consecutive.replace("    @length(UInt[8])\n    title: Text\n", "")
    check(fixed, "Table", "PROVED", "2 counted lists")
    check(fixed.replace("List[Row]", "List[UInt[16]]"), "Table", "PROVED", "independent list offsets")
    check(consecutive.replace("@count(UInt[8])", "@count(UInt[64])"), "Table",
          "E_PROOF_UNKNOWN", "automatic length prefix")

    list_tail = """@derive(BinaryHeader)
struct Notes:
    @little_endian
    id: UInt[16]
    @count(UInt[8])
    @little_endian
    data: List[Int[16]]

@derive(BinaryHeader)
struct Message:
    omit: UInt[1]
    count: UInt[7]
    @count(count)
    entries: List[UInt[8]]
    @when(omit, 0)
    notes: Option[Notes]
"""
    for first in (8, 16, 32):
        for second in (8, 16, 32):
            case = list_tail.replace("List[UInt[8]]", f"List[UInt[{first}]]")
            check(case.replace("List[Int[16]]", f"List[Int[{second}]]"),
                  "Message", "PROVED", "independent list offsets")

    counted_rows = """@derive(BinaryHeader)
struct Row:
    @little_endian
    value: UInt[8]

@derive(BinaryHeader)
struct Table:
    @count(UInt[8])
    rows: List[Row]
"""
    for bits in (8, 16, 32):
        check(counted_rows.replace("value: UInt[8]", f"value: UInt[{bits}]"),
              "Table", "PROVED", "counted record list")

    nested_switch = """@derive(BinaryHeader)
struct Meta:
    channel: UInt[4]
    kind: UInt[4]
    @little_endian
    size: UInt[16]

@derive(BinaryHeader)
struct Detail:
    @little_endian
    number: Int[16]
    @rest
    extra: Bytes

enum Content:
    Event(detail: Detail)
    Unknown(data: Bytes)

@derive(BinaryHeader)
struct Envelope:
    meta: Meta
    @switch(meta.kind, 2: Event, _: Unknown)
    @length(meta.size)
    payload: Content
"""
    check(nested_switch, "Envelope", "PROVED", "nested record boundaries")
    check(nested_switch.replace("meta.size)", "meta.size + 1)"), "Envelope", "E_PROOF_UNKNOWN")

    tagged = """enum Body:
    Count(n: Int[16])
    Empty
    Unknown(data: Bytes)

@derive(BinaryHeader)
struct Envelope:
    @little_endian
    kind: UInt[16]
    @switch(kind, 0: Empty, 65535: Count, _: Unknown)
    @length(UInt[16])
    @little_endian
    payload: Body
"""
    check(tagged, "Envelope", "PROVED", "variant selection")
    check(tagged.replace("65535: Count", "2: Count"), "Envelope", "PROVED", "unknown tag preservation")

    for tag in (8, 16, 24, 32):
        for size in (8, 16, 32):
            case = (tagged.replace("kind: UInt[16]", f"kind: UInt[{tag}]")
                    .replace("65535:", f"{2**tag - 1}:")
                    .replace("length(UInt[16])", f"length(UInt[{size}])"))
            check(case, "Envelope", "PROVED", "variant selection")

    paired = """@derive(BinaryHeader)
struct Chunk:
    coding: UInt[2]
    @prefix_int
    length: UInt[64]
    @length(length)
    data: Bytes

@derive(BinaryHeader)
struct Fields:
    flags: UInt[3]
    @prefix_int
    code: UInt[64]
    @when(code, 0)
    label: Option[Chunk]
    payload: Chunk
"""
    check(paired, "Fields", "PROVED", "child byte order")
    check(paired.replace("@when(code, 0)", "@when(code, 1)"), "Fields", "E_PROOF_UNKNOWN")

    positioned = """function field(borrow data: Bytes, start: UInt[64]) -> UInt[8]:
    requires start < data.byte_length()
    ensures result == ((data[start] & 127) as UInt[8])
    val byte = data.get(start).value_or(0)
    return byte & 127
"""
    check(positioned, "field", "PROVED")
    check(positioned.replace("data[start]", "data[0]"), "field", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    shifted = """function digit(x: UInt[64], y: UInt[64]) -> UInt[64]:
    requires y <= 65535
    requires x >= y + 128
    requires x <= y + 383
    ensures result >= 1
    ensures result <= 2
    return (x - y) >> 7
"""
    check(shifted, "digit", "PROVED")
    for off_by_one in (shifted.replace("+ 128", "+ 127"), shifted.replace("+ 383", "+ 384")):
        check(off_by_one, "digit", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    digits = """function shrink(x: UInt[64]) -> UInt[64]:
    var n = x
    while n >= 128:
        n = n >> 7
    return n

function leading(x: UInt[64]) -> UInt[64]:
    requires x >= 16384
    requires x < 2097152
    ensures result == (x >> 14)
    return shrink(x)
"""
    check(digits, "leading", "PROVED")
    check(digits.replace(">> 7", ">> 6"), "leading", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # Eleven backedges and the exit fit. A twelfth backedge must not
    # silently make the pre-exit value the result of the call.
    deep = """function shrink(x: UInt[64]) -> UInt[64]:
    var n = x
    while n >= 128:
        n = n >> 1
    return n

function leading(borrow input: Bytes) -> Bytes:
    assert shrink(262144) == 64
    return input
"""
    check(deep.replace("262144", "131072"), "leading", "PROVED")
    check(deep, "leading", "E_PROOF_UNKNOWN")
    check(deep.replace("== 64", "== 128"), "leading", "E_COUNTEREXAMPLE", "E_ASSERT")

    utf8 = r"""function valid(borrow s: Text) -> Bytes:
    ensures result.byte_length() == s.byte_length()
    ensures result.decode_utf8() == Ok(s)
    return s.encode_utf8()

function raw(borrow data: Bytes) -> Bytes:
    match data.decode_utf8():
        case Err(EncodingError.InvalidUtf8(offset)):
            assert offset < data.byte_length()
        case Ok(s):
            assert s.encode_utf8() == data
    return data

function only_ascii(borrow s: Text) -> UInt[64]:
    ensures result <= 1
    return s.byte_length()

function swapped(borrow a: Bytes, borrow b: Bytes) -> Bytes:
    requires a.byte_length() == b.byte_length()
    requires a.decode_utf8().ok().is_some()
    ensures result.decode_utf8().ok().is_some()
    return b

function trimmed(borrow s: Text) -> Bytes:
    requires s.byte_length() > 0
    ensures result.decode_utf8().ok().is_some()
    val data = s.encode_utf8()
    return data[:data.byte_length() - 1]

function offset(borrow data: Bytes) -> Bytes:
    match data.decode_utf8():
        case Err(EncodingError.InvalidUtf8(i)):
            assert i == 0
        case Ok(_):
            return data
    return data

function split(borrow data: Bytes) -> Bytes:
    requires data.byte_length() >= 1
    val part = data[1:]
    match part.decode_utf8():
        case Ok(text):
            assert text.encode_utf8() == part
        case Err(EncodingError.InvalidUtf8(i)):
            assert i + 1 < data.byte_length()
    return data

function bad(borrow data: Bytes) -> Bytes:
    requires data.byte_length() >= 1
    ensures result.decode_utf8().ok().is_some()
    return data[:1]

function literal() -> Bytes:
    ensures result.decode_utf8() == Err(EncodingError.InvalidUtf8(1))
    return b"x\xed\xa0\x80"
"""
    for name in ("valid", "raw", "split", "literal"):
        check(utf8, name, "PROVED")
    for name in ("only_ascii", "swapped", "trimmed", "bad"):
        check(utf8, name, "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(utf8, "offset", "E_COUNTEREXAMPLE", "E_ASSERT")
    check("""@derive(BinaryHeader)
struct Pair:
    size: UInt[8]
    @length(size)
    first: Text
    @length(UInt[16])
    @little_endian
    second: Text
""", "Pair", "PROVED", "UTF-8 error offset")

    arrays = """function exact(borrow data: Bytes) -> Array[UInt[8], 6]:
    requires data.byte_length() == 6
    ensures result.to_bytes() == data
    return data.to_array(6).value_or(array.fill(0))

function test(borrow data: Bytes) -> Bool:
    ensures result == (data.byte_length() == 6)
    return data.to_array(6).is_some()

function swapped(a: Array[UInt[8], 6], b: Array[UInt[8], 6]) -> Bytes:
    ensures result[:6] == a.to_bytes()
    return b.to_bytes() + a.to_bytes()

function snapshot(borrow data: Bytes) -> Bytes:
    requires data.byte_length() == 6
    ensures result == data
    var a = data.to_array(6).value_or(array.fill(0))
    val before = a.to_bytes()
    a[0] = 7
    return before
"""
    prefix_array = """function prefix(a: Array[UInt[8], 6], count: UInt[64]) -> Bytes:
    requires count <= 6
    ensures result == a.to_bytes()[:count]
    return a.to_bytes(count)
"""
    check(prefix_array, "prefix", "PROVED")
    check(prefix_array.replace("count <= 6", "count <= 7").replace(
        "result == a.to_bytes()[:count]", "result.byte_length() == count"),
        "prefix", "E_COUNTEREXAMPLE", "E_INDEX")
    for name in ("exact", "test", "snapshot"):
        check(arrays, name, "PROVED")
    check(arrays, "swapped", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(arrays.replace("== 6)", "== 5)"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(arrays.replace("return before", "return a.to_bytes()"), "snapshot",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""const WIDTH = 2
@derive(BinaryHeader)
struct Test:
    flags: UInt[8]
    @when(flags, 1)
    tag: Option[Array[UInt[8], WIDTH + 1]]
    empty: Array[UInt[8], 0]
    @rest
    rest: Bytes
""", "Test", "PROVED", "1 or 4 bytes + rest")
    check("""@derive(BinaryHeader)
struct Wide:
    data: Array[UInt[8], 4097]
""", "Wide", "PROVED", "4097 bytes")

    records = (Path(__file__).parent / "fixtures/prove_records.lsyn").read_text()
    for name in ("Batch", "rebuild", "column", "pack"):
        check(records, name, "PROVED")
    check(records.replace("UInt[16]", "Int[24]"), "Batch", "PROVED", "record alignment")
    swapped = records.replace("entry.left, entry.right", "entry.right, entry.left")
    check(swapped, "rebuild", "E_COUNTEREXAMPLE", "Pair(left = 0, right = 1)")
    check(swapped.replace("    ensures result ==", "    requires items.length() > 300\n    ensures result =="),
          "rebuild", "E_PROOF_UNKNOWN")
    mixed = records + """
function mixed(borrow a: List[Pair], borrow b: List[Pair]) -> List[Pair]:
    requires a.length() == b.length()
    ensures result == a
    var out: List[Pair] = []
    while out.length() < a.length():
        val i = out.length()
        out.append(Pair(a[i].left, b[i].right))
    return out
"""
    check(mixed, "mixed", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(mixed.replace("    requires a.length()", "    requires a.length() > 300\n    requires a.length()"),
          "mixed", "E_PROOF_UNKNOWN")
    check(records.replace("items[i].right", "items[i].left"), "column", "E_COUNTEREXAMPLE")
    check(records.replace("items[out.length()].right", "items[out.length() + 1].right"),
          "column", "E_COUNTEREXAMPLE", "E_INDEX")
    for wrong in ("1 + 4 * i", "2 + 4 * i"):
        check(records.replace("3 + 4 * i", wrong), "pack", "E_COUNTEREXAMPLE")
    check(records.replace("read_le_at", "read_be_at"), "pack", "E_COUNTEREXAMPLE")
    check(records.replace("struct Pair:", '@magic(b"XY")\nstruct Pair:'), "Batch", "E_PROOF_UNKNOWN")

    lists = (Path(__file__).parent / "fixtures/prove_lists.lsyn").read_text()
    for name in ("copy_words", "grow", "methods", "words", "combine", "sublist",
                 "split_copy", "branch", "reverse", "rejoin", "evens", "roundtrip"):
        check(lists, name, "PROVED", "list bounds and MIR contracts")
    check(lists.replace("< words.length()", "<= words.length()"), "copy_words",
          "E_COUNTEREXAMPLE", "([]): E_INDEX")
    check(lists.replace("words[out.length()]", "words[out.length() + 1]"), "copy_words",
          "E_COUNTEREXAMPLE", "([0]): E_INDEX")
    check(lists.replace("== words.length()", "== words.length() + 1"), "copy_words",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(lists.replace("out.append(words[out.length()])", "out.append(0)"),
          "copy_words", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(lists.replace("return a + b", "return b + a"), "split_copy", "E_COUNTEREXAMPLE")
    check(lists.replace("words[start + i]", "words[i]"), "sublist", "E_COUNTEREXAMPLE")
    check(lists.replace("data[::2]", "data[::-2]"), "evens", "E_COUNTEREXAMPLE")
    check(lists.replace("words[::-1]", "words[:]"), "reverse", "E_COUNTEREXAMPLE")
    wrong = lists.replace("out.append(words[6])", "out.append(words[0])")
    check(wrong, "branch", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # A branch beyond all probes must also invalidate the induction step.
    check(wrong.replace("i == 6", "i == 300"), "branch", "E_PROOF_UNKNOWN")
    check(wrong.replace("result == words\n", "result.length() == words.length()\n"),
          "branch", "PROVED", "list bounds")
    check("""function mixed(borrow a: List[Int], borrow b: List[Int]) -> List[Int]:
    requires a.length() == b.length()
    ensures result == a
    var out: List[Int] = []
    for i in range(a.length()):
        if i == 2:
            out.append(b[i])
        else:
            out.append(a[i])
    return out
""", "mixed", "E_COUNTEREXAMPLE", "([0, 1, 2], [1, 2, 3])")
    check(lists.replace("cursor += 4", "cursor += 3"), "words", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(lists.replace("UInt[32]](cursor)", "UInt[31]](cursor)").replace("word.value_or(0)", "word.value_or(0) as UInt[32]"),
          "words", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(lists.replace("read_be_at::[UInt[32]](cursor)", "read_le_at::[UInt[32]](cursor)"),
          "words", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(lists.replace("to_le_bytes()", "to_be_bytes()"), "words", "E_COUNTEREXAMPLE")
    codec = lists[lists.index("function roundtrip"):]
    for width in range(8, 65, 8):
        for typ in ("UInt", "Int"):
            for endian, other in (("be", "le"), ("le", "be")):
                case = (codec.replace("UInt[32]", f"{typ}[{width}]").replace("4 * ", f"{width // 8} * ")
                        .replace("_be_", f"_{endian}_"))
                check(case, "roundtrip", "PROVED", "list bounds")
                swapped = case.replace(f"item.to_{endian}_bytes()", f"item.to_{other}_bytes()")
                check(swapped, "roundtrip", "PROVED" if width == 8 else "E_COUNTEREXAMPLE")
    for before, after in (("4 + 4 * i", "3 + 4 * i"), ("item.to_be_bytes()", "item.to_le_bytes()"),
                          ("item.to_be_bytes()", "values[0].to_be_bytes()"), ('b"".join', 'b"!".join')):
        check(codec.replace(before, after), "roundtrip", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # Beyond all byte probes, distinct offsets or byte orders must still fail induction.
    large = codec.replace("4 + 4 *", "512 + 4 *").replace("data[4:", "data[512:")
    check(large, "roundtrip", "PROVED")
    check(large.replace("item.to_be_bytes()", "item.to_le_bytes()"), "roundtrip", "E_PROOF_UNKNOWN")
    check(large.replace("512 + 4 * i", "511 + 4 * i"), "roundtrip", "E_PROOF_UNKNOWN")
    snapshot = """function snap(words: List[Int]) -> UInt[64]:
    requires words.length() < 255
    ensures result == words.length()
    var items = words
    val before = items
    items.append(42)
    assert items.length() == before.length() + 1
    return before.length()
"""
    check(snapshot, "snap", "PROVED", "list bounds")
    # Without a bound, the append may exceed the implementation ceiling.
    check(snapshot.replace("    requires words.length() < 255\n", ""), "snap", "E_PROOF_UNKNOWN")
    check("""function every_second(borrow words: List[UInt[8]]) -> List[UInt[8]]:
    ensures result.length() == words.length()
    var out: List[UInt[8]] = []
    for i in range(0 as UInt[64], words.length()):
        if i % 2 == 0:
            out.append(words[i])
    return out
""", "every_second", "E_COUNTEREXAMPLE", "([0, 1]): E_POSTCONDITION")
    encoded = (Path(__file__).parent / "fixtures/prove_list_encode.lsyn").read_text()
    for name in ("greeting", "extension", "identity", "window", "offset"):
        check(encoded, name, "PROVED", "list bounds")
    for name, old, new in (("greeting", "result[2 + i]", "result[1 + i]"),
                           ("extension", "read_be_at::[UInt[32]]", "read_le_at::[UInt[32]]"),
                           ("extension", "4 + 4 * i", "3 + 4 * i"),
                           ("identity", "1 + 3 * i", "2 + 3 * i"),
                           ("window", "first + i", "i"),
                           ("offset", "1 + 4 * i", "2 + 4 * i")):
        check(encoded.replace(old, new), name, "E_COUNTEREXAMPLE")
    identity = encoded[encoded.index("function identity"):encoded.index("function window")]
    for width in range(8, 65, 8):
        for sign in ("Int", "UInt"):
            case = identity.replace("Int[24]", f"{sign}[{width}]").replace("3 * i", f"{width // 8} * i")
            for order, other in (("be", "le"), ("le", "be")):
                direct = case.replace("_le_", f"_{order}_")
                check(direct, "identity", "PROVED")
                wrong = direct.replace(f"to_{order}_bytes", f"to_{other}_bytes")
                check(wrong, "identity", "PROVED" if width == 8 else "E_COUNTEREXAMPLE")
    wide = identity.replace("Int[24]", "UInt[504]").replace("3 * i", "63 * i")
    check(wide, "identity", "E_PROOF_UNKNOWN")
    check(wide.replace("    ensures", "    requires values.length() <= 65535\n    ensures"),
          "identity", "PROVED")
    # No probes reach this case. Alignment must be exact, even when the
    # shifted read still fits because of the one-byte suffix.
    large = identity.replace("    ensures", "    requires values.length() > 300\n    ensures")
    check(large, "identity", "PROVED")
    check(large.replace("1 + 3 * i", "2 + 3 * i"), "identity", "E_PROOF_UNKNOWN")
    check(large.replace("to_le_bytes", "to_be_bytes"), "identity", "E_PROOF_UNKNOWN")
    # Discard a displacement only when the two lengths are provably equal.
    displaced = (large.replace("borrow values:", "left: UInt[16], right: UInt[16], borrow values:")
                 .replace("    ensures", "    requires (left as UInt[64]) == (right as UInt[64])\n    ensures")
                 .replace("1 + 3 * i", "1 + ((left as UInt[64]) - (right as UInt[64])) + 3 * i"))
    check(displaced, "identity", "PROVED")
    shifted = displaced.replace("== (right as UInt[64])", "== (right as UInt[64]) + 1")
    check(shifted, "identity", "E_PROOF_UNKNOWN")
    check(shifted.replace("    requires values.length() > 300\n", ""),
          "identity", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # The input bytes carried through the reader loop must stay the same
    # on every backedge, including branches missed by both samples.
    changed = identity.replace("val raw =", "var raw =").replace(
        "        val word", "        if i == 300:\n            raw = raw[::-1]\n        val word")
    check(changed, "identity", "E_PROOF_UNKNOWN")
    # Constant terms of scaled differences must round toward minus infinity.
    scaled = """from std import iter

function test(n: UInt[16]) -> UInt[64]:
    ensures iter.all(range(result), i => 3 * i + 2 < 3 * result)
    return n as UInt[64]
"""
    check(scaled, "test", "PROVED")
    check(scaled.replace("+ 2", "+ 3"), "test", "E_COUNTEREXAMPLE", "(1)")
    with tempfile.TemporaryDirectory() as output:
        # Cross-check the independently proved loops against the generated codecs.
        fixture = Path(output) / "lists.lsyn"
        standards = Path(__file__).resolve().parents[2] / "examples/protocol/standards"
        for module in ("socks.lsyn", "rtp.lsyn"):
            (fixture.parent / module).write_bytes((standards / module).read_bytes())
        fixture.write_text("import socks\nimport rtp\n" + lists + encoded[encoded.index("function greeting"):] + r"""
@entry
function main():
    var data = b""
    for i in range(0 as UInt[64], 256 as UInt[64]):
        val tag = i.try_as::[UInt[8]]().ok().value_or(0)
        val offer = b"\x05" + tag.to_be_bytes() + data + b"\xff"
        val offered = methods(offer)
        assert offered.length() == i
        assert greeting(offered) == offer[:2 + i]
        assert socks.encode_Greeting(socks.Greeting(offered)) == Some(greeting(offered))
        assert socks.read_Greeting(offer) == Some((socks.Greeting(offered), 2 + i))
        assert socks.read_offer(offer).is_some() == (i > 0)
        assert socks.read_Greeting(offer[:1 + i]) == None
        data = data + tag.to_be_bytes()
    val raw = b"\xbe\xde\x00\x02\x01\x02\x03\x04\xff\xff\xff\xff!"
    val block = words(raw)
    assert extension(block) == raw[:12]
    assert rtp.encode_Extension(rtp.Extension(48862, block)) == Some(extension(block))
    assert offset(block) == b"!" + raw[4:12] + b"?"
    assert identity([]) == []
    assert identity([-8388608, -1, 0, 8388607]) == [-8388608, -1, 0, 8388607]
    assert window([0, 1, 258, 65535], 1, 3) == b"\x01\x00\x02\x01"
    assert roundtrip(raw, 0) == b""
    assert roundtrip(raw, 1) == raw[4:8]
    assert roundtrip(raw, 2) == raw[4:12]
    assert roundtrip(data, 63) == data[4:]
    assert block == [16909060, 4294967295]
    assert rtp.read_Extension(raw) == Some((rtp.Extension(48862, block), 12))
    assert rtp.read_Extension(raw[:11]) == None
    assert copy_words(block) == block
    assert words(b"\x00\x00\x00\x00") == []
    assert grow(255).length() == 255
    assert combine([1, 2], [3]) == [1, 2, 0, 3]
    var items: List[Int] = []
    for n in range(0 as UInt[64], 12 as UInt[64]):
        assert branch(items) == items
        assert reverse(items) == items[::-1]
        assert evens(items) == items[::2]
        for cut in range(0 as UInt[64], n + 1):
            assert split_copy(items, cut) == items
            assert rejoin(items, cut) == items
            for stop in range(cut, n + 1):
                assert sublist(items, cut, stop) == items[cut:stop]
        items.append(n as Int)
""")
        binary = Path(output) / "lists"
        subprocess.run([cli, "build", "-O2", fixture, binary], check=True)
        for command in ([cli, "start", fixture], [cli, "start-jit", fixture], [binary]):
            subprocess.run(command, check=True)

    calls = """function collect(borrow data: Bytes, count: UInt[16]) -> List[UInt[8]]:
    requires data.byte_length() >= (count as UInt[64])
    ensures result.length() == (count as UInt[64])
    var out: List[UInt[8]] = []
    while out.length() < (count as UInt[64]):
        out.append(data[out.length()])
    return out

function wrapper(n: UInt[16], borrow data: Bytes) -> List[UInt[8]]:
    return collect(data, n)

function twice(borrow a: Bytes, borrow b: Bytes, n: UInt[16]) -> UInt[64]:
    requires a.byte_length() >= (n as UInt[64])
    requires b.byte_length() >= (n as UInt[64])
    ensures result == 2 * (n as UInt[64])
    val x = wrapper(n, a)
    val y = wrapper(n, b)
    return x.length() + y.length()
"""
    check(calls, "twice", "PROVED", "list bounds")
    check(calls.replace("    requires b.byte_length() >= (n as UInt[64])\n", ""),
          "twice", "E_COUNTEREXAMPLE", "E_PRECONDITION")
    check(calls.replace("result.length() ==", "result.length() !="),
          "twice", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""@derive(BinaryHeader)
struct Tail:
    @count(UInt[8])
    values: List[UInt[16]]
    other: UInt[8]
""", "Tail", "E_PROOF_UNKNOWN")

    # Projection needs all links to the goal, even when discovered in reverse.
    # An unrelated component still has to admit a witness.
    linked = """function bounded(borrow data: Bytes, a: UInt[16], b: UInt[16], c: UInt[16], d: UInt[16], x: UInt[16], y: UInt[16]) -> UInt[64]:
    requires data.byte_length() >= (c as UInt[64]) + (d as UInt[64])
    requires (c as UInt[64]) >= 2 * (b as UInt[64])
    requires (b as UInt[64]) >= 2 * (a as UInt[64])
    requires (x as UInt[64]) + (y as UInt[64]) <= 5
    ensures result <= data.byte_length()
    return 4 * (a as UInt[64])
"""
    check(linked, "bounded", "PROVED")
    check(linked.replace("<= 5", "<= 5\n    requires (x as UInt[64]) + (y as UInt[64]) >= 6"),
          "bounded", "E_PROOF_UNKNOWN")

    window = """@derive(BinaryHeader)
struct Envelope:
    tag: UInt[8]
    @rest
    body: Bytes

function whole(borrow data: Bytes) -> UInt[64]:
    requires data.byte_length() >= 1
    ensures result == data.byte_length()
    val (message, end) = read_Envelope(data + b"!").value_or((Envelope(0,b""),0))
    return end
"""
    check(window, "whole", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(window.replace('read_Envelope(data + b"!")',
                         'scan_Envelope(data + b"!", 0, data.byte_length()).ok().value_or(None)'),
          "whole", "PROVED")

    check(clamp, "clamp", "PROVED", "18 admitted of 27")
    check(clamp.replace("return low", "return value"), "clamp", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(clamp.replace("if value < low:", "if low > value:"), "clamp", "PROVED")
    check(clamp.replace("requires low <= high", "requires low < low"), "clamp", "E_PROOF_UNKNOWN", "excludes")
    for number in [0, 1, huge, -huge]:
        check(f"""function bad(x: Int) -> Int:
    ensures result != {number}
    return x
""", "bad", "E_COUNTEREXAMPLE", f"({number})")
    check(f"""function interior(x: Int, y: Int) -> Bool:
    requires x > {huge} and y < {huge+3}
    ensures result
    return x >= y
""", "interior", "E_COUNTEREXAMPLE", f"({huge+1}, {huge+2})")
    for kind, boundary in [("Int[8]", -128), ("UInt[8]", 255), ("Int[64]", 2**63-1)]:
        check(f"""function edge(x: {kind}) -> {kind}:
    assert x != {boundary}
    return x
""", "edge", "E_COUNTEREXAMPLE", f"({boundary})")
    check("""function flip(x: Bool) -> Bool:
    ensures result != x
    return not x
""", "flip", "PROVED", "2 admitted of 2")
    inc = """function inc(x: UInt[8]) -> UInt[8]:
    requires x < 255
    ensures result > x
    return x + 1
"""
    check(inc, "inc", "PROVED", "255 admitted of 256")
    check(inc.replace("x < 255", "x <= 255"), "inc", "E_COUNTEREXAMPLE", "(255): E_OVERFLOW")
    check(inc.replace("UInt[8]", "Int"), "inc", "PROVED", "affine partitions")
    check(inc.replace("UInt[8]", "UInt[32]"), "inc", "PROVED", "affine partitions")
    check("""function quotient(x: UInt[8]) -> UInt[8]:
    ensures result <= 8
    return 8 // x
""", "quotient", "E_COUNTEREXAMPLE", "E_DIVIDE_ZERO")
    check("""function plain(x: Int) -> Int:
    return x
""", "plain", "E_PROOF_UNKNOWN", "no ensures")
    check("""function call(x: Int) -> Int:
    ensures result == x
    return helper(x)
function helper(x: Int) -> Int:
    return x
""", "call", "PROVED")
    check("""function spin(flag: Bool) -> Bool:
    ensures result == flag
    while flag:
        pass
    return flag
""", "spin", "E_PROOF_UNKNOWN")
    check("""function absolute(x: Int) -> Int:
    ensures result >= 0
    ensures result == x or result == -x
    if x < 0:
        return -x
    return x
""", "absolute", "PROVED")
    check("""function opposite(x: Int, y: Int) -> Bool:
    requires x > 0 and y < 0
    ensures result
    return x != -y
""", "opposite", "E_COUNTEREXAMPLE", "(1, -1)")
    # Repeated edits of the same file must invalidate the result without
    # accumulating proof, object or cache files in the user's directory.
    for i in range(12):
        check(f"""function bound(x: Int) -> Int:
    requires x <= {i}
    ensures result <= 5
    return x
""", "bound", "PROVED" if i <= 5 else "E_COUNTEREXAMPLE")
    check("""function side_effect(x: Int) -> Int:
    ensures result == x
    ignore console.write_line("never execute this")
    return x
""", "side_effect", "E_PROOF_UNKNOWN")
    distance = """function distance(a: UInt[8], b: UInt[8]) -> UInt[8]:
    ensures (result == 0) == (a == b)
    if a < b:
        return b - a
    return a - b
"""
    check(distance, "distance", "PROVED", "65536 admitted of 65536")
    check(distance.replace("return b - a", "return a - b"), "distance", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(distance.replace("UInt[8]", "UInt[9]"), "distance", "PROVED", "paired affine")

    # Infinite domains and checked machine integers share the affine analysis.
    wide = inc.replace("UInt[8]", "UInt[64]").replace("255", str(2**64 - 1))
    check(wide, "inc", "PROVED", "affine partitions")
    check(wide.replace("x <", "x <="), "inc", "E_COUNTEREXAMPLE", f"({2**64 - 1}): E_OVERFLOW")
    check("""function negate(x: Int[64]) -> Int[64]:
    ensures result == result
    return -x
""", "negate", "E_COUNTEREXAMPLE", f"({-2**63}): E_OVERFLOW")
    check("""function cancel(x: Int[32]) -> Int[32]:
    ensures result == x
    return (x + 10) - 10
""", "cancel", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check("""function sum(x: Int, y: Int) -> Int:
    ensures result - x == y
    ensures result - y == x
    return x + y
""", "sum", "PROVED", "affine partitions")
    check(f"""function huge(x: Int) -> Int:
    ensures result != {2*huge+1}
    return 2 * x + 1
""", "huge", "E_COUNTEREXAMPLE", f"({huge})")
    check("""function choose(x: Int, flag: Bool) -> Int:
    ensures result >= 0
    var y = 3 * x - 10
    if flag:
        y = 12 - x
    if y < 0:
        y = 0
    return y
""", "choose", "PROVED")
    check("""function merged(x: Int, flag: Bool) -> Int:
    ensures result != 100
    var y = 3 * x
    if flag:
        y = 12 - x
    return y
""", "merged", "E_COUNTEREXAMPLE", "(-88, true)")
    for body, reason, refutable in [
        ("return x * x", "nonlinear", False),
        ("return x // 2", "not affine", True),
        ("return x % 2", "not affine", False),
        ("return 37 * x + 41 * y", "projection period", True),
        ("return (x * " + str(2**300) + ") * " + str(2**300), "coefficient", True),
    ]:
        code = f"""function skip(x: Int, y: Int) -> Int:
    requires x >= 0
    requires y >= 0
    ensures result >= 0
    {body}
"""
        check(code, "skip", "E_PROOF_UNKNOWN", reason)
        if refutable:
            check(code.replace("    requires x >= 0\n", ""), "skip", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    repeat = """function repeat_add(x: Int) -> Int:
    ensures result == 4 * x
    var total = 0
    var i = 0
    while i < 4:
        total += x
        i += 1
    return total
"""
    for n in (0, 1, 3, 4, 5, 10):
        check(repeat.replace("i < 4", f"i < {n}"), "repeat_add",
              "PROVED" if n == 4 else "E_COUNTEREXAMPLE")
    check(repeat.replace("i < 4", "i < 10000"), "repeat_add", "E_PROOF_UNKNOWN", "budget")
    check(repeat.replace("i < 4", "i < x"), "repeat_add", "E_COUNTEREXAMPLE", "(1): E_POSTCONDITION")
    check(repeat.replace("i = 0", "i = x").replace("i < 4", "i < x + 4"), "repeat_add", "PROVED")
    check(repeat.replace("i += 1", "i += 1\n        if i == 3:\n            assert total != 12345"),
          "repeat_add", "E_COUNTEREXAMPLE", "(4115): E_ASSERT")
    check("""function spin(x: Int) -> Int:
    ensures result == x + 1
    while x > 0:
        pass
    return x + 1
""", "spin", "E_PROOF_UNKNOWN", "E_LIMIT")
    check("""function bump(x: UInt[32]) -> UInt[32]:
    ensures result >= x
    var y = x
    var i = 3
    while i > 0:
        y += 1
        i -= 1
    return y
""", "bump", "E_COUNTEREXAMPLE", "(4294967293): E_OVERFLOW")
    nested = """function scale(x: Int) -> Int:
    var y = 0
    var i = 2
    while i != 0:
        var j = 1
        while j <= 3:
            y += x
            j += 1
        i -= 1
    return y

function sign(x: Int) -> Int:
    ensures result >= 0
    if x < 0:
        return scale(-x)
    return scale(x)
"""
    check(nested, "sign", "PROVED")
    check(nested.replace("y += x", "y += x\n            if y == 12345:\n                return -1"),
          "sign", "E_COUNTEREXAMPLE")

    small_range = """function count(n: UInt[4]) -> UInt[4]:
    ensures result == n
    var y: UInt[4] = 0
    for i in range(n):
        y += 1
    return y
"""
    check(small_range, "count", "PROVED", "exhaustive, 16 admitted of 16")
    check(small_range.replace("range(n)", "range(0, n, 2)"), "count", "E_COUNTEREXAMPLE", "(2)")
    bounded = """function repeat(n: Int, x: Int) -> Int:
    requires 0 <= n and n <= 8
    ensures result == n * x
    var y = 0
    for i in range(n):
        y += x
    return y
"""
    check(bounded, "repeat", "PROVED", "bounded inputs, affine partitions, 9 admitted of 9")
    check(bounded.replace("range(n)", "range(n + 1)"), "repeat", "E_COUNTEREXAMPLE", "(0, -1)")
    check(bounded.replace("y += x", "y += x\n        if i == 7:\n            assert x != 991"),
          "repeat", "E_COUNTEREXAMPLE", "(8, 991)")
    check(bounded.replace("for i in range(n):", "var i = 0\n    while i < n:\n        i += 1"),
          "repeat", "PROVED", "9 admitted of 9")
    for guard, size in [
        ("n >= 0\n    requires n <= 8", 9),
        ("n == 3 or n == 9", 2),
        ("not (n < 0 or n > 8)", 9),
        ("n >= -n and -n >= -8", 9),
        ("n > -1 and n < 7", 7),
    ]:
        check(bounded.replace("0 <= n and n <= 8", guard), "repeat", "PROVED",
              f"{size} admitted of {size}")
    check(bounded.replace("0 <= n and n <= 8", "n == -1 or n == 4"),
          "repeat", "E_COUNTEREXAMPLE", "(-1, -1)")
    for guard in ("n >= 0 or n <= 8", "n <= 8",
                  "(n >= 0 and n <= 8) or n == x"):
        check(bounded.replace("0 <= n and n <= 8", guard), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(bounded.replace("n <= 8", "n <= 65536"), "repeat", "PROVED", "polynomial loop induction")
    guarded_range = """function guard(n: UInt[32]) -> UInt[32]:
    requires n + 1 > n
    requires n < 8
    ensures result == n
    var y: UInt[32] = 0
    for i in range(n):
        y += 1
    return y
"""
    # Narrowing with the second requires would hide overflow on UInt[32].max.
    check(guarded_range, "guard", "E_COUNTEREXAMPLE", "(4294967295): E_OVERFLOW")
    check(guarded_range.replace("    requires n + 1 > n\n", ""), "guard", "PROVED",
          "bounded inputs, exhaustive, 8 admitted of 8")
    check(guarded_range.replace("UInt[32]", "UInt[8]"), "guard", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(bounded.replace("    ensures", "    requires x >= -2 and x <= 2\n    ensures"),
          "repeat", "PROVED", "exhaustive, 45 admitted of 45")
    check(bounded.replace("n: Int", "n: UInt[4]").replace("n * x", "x * 0"),
          "repeat", "E_COUNTEREXAMPLE")
    check(f"""function square(x: Int) -> Int:
    requires x >= {huge} and x <= {huge + 2}
    ensures result != {(huge+1)**2}
    return x * x
""", "square", "E_COUNTEREXAMPLE", f"({huge+1})")
    check("""function product(n: Int, x: Int) -> Int:
    requires n >= 0 and n <= 4
    ensures result == n * x
    return helper(n, x)

function helper(k: Int, value: Int) -> Int:
    requires k < 4
    var y = 0
    for i in range(k):
        y += value
    return y
""", "product", "E_COUNTEREXAMPLE", "(4, 0): E_PRECONDITION")

    # No upper bound. Samples suggest an invariant but only polynomial
    # identities for every step and a decreasing guard justify acceptance.
    induction = "polynomial loop induction"
    unbounded = bounded.replace(" and n <= 8", "")
    check(unbounded, "repeat", "PROVED", induction)
    check(unbounded.replace("range(n)", "range(n, 0, -1)"), "repeat", "PROVED", induction)
    check(unbounded.replace("y += x", "assert i < n\n        assert y == i * x\n        y += x"),
          "repeat", "PROVED", induction)
    check(unbounded.replace("range(n)", "range(n + 1)"), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unbounded.replace("range(n)", "range(0, n, 2)"), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unbounded.replace("    requires 0 <= n\n", ""), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unbounded.replace("0 <= n", "n < 0"), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unbounded.replace("y += x", "assert i < n - 1\n        y += x"), "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(unbounded.replace("y += x", "assert i * (i - 1) == 0\n        y += x"), "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(unbounded.replace("y += x", "if i == 17:\n            break\n        y += x"),
          "repeat", "E_COUNTEREXAMPLE", "(18, 1): E_POSTCONDITION")
    check(unbounded.replace("var y = 0", "var y = 1"), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unbounded.replace("y += x", "y += x + i * (i - 1)"), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unbounded.replace("y += x", "y += x + " + str(2**300) + " * " + str(2**300)),
          "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function gap(a: Int, b: Int, x: Int) -> Int:
    requires a <= b
    ensures result == (b - a) * x
    var y = 0
    for i in range(a, b):
        y += x
    return y
""", "gap", "PROVED", induction)
    # Strided induction must derive the first failing guard, including
    # a partial final batch. Two matching samples alone are insufficient.
    batches = """function batches(n: Int) -> Int:
    requires n >= 0
    ensures result == (n + 2) // 3
    var count = 0
    for i in range(0, n, 3):
        assert i == count * 3
        assert i < n
        count += 1
    return count
"""
    check(batches, "batches", "PROVED", induction)
    check(batches.replace("n >= 0", "n >= -2"), "batches", "PROVED", induction)
    check(batches.replace("n >= 0", "n < 0").replace("(n + 2) // 3", "0"), "batches", "PROVED", induction)
    check(batches.replace("i == count * 3", "i // 3 == count"), "batches", "PROVED", induction)
    backwards = batches.replace("0, n, 3", "n, 0, -3").replace("i == count * 3", "i == n - count * 3")
    backwards = backwards.replace("i < n", "i > 0")
    check(backwards, "batches", "PROVED", induction)
    check(backwards.replace("n + 2", "n + 1"), "batches", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(batches.replace("n + 2", "n + 3"), "batches", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(batches.replace("n >= 0", "n >= -3"), "batches", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(batches.replace("i < n", "i + 1 < n"), "batches", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(batches.replace("0, n, 3", "0, n, 0"), "batches", "E_COUNTEREXAMPLE", "range step must not be zero")
    check(batches.replace("n >= 0", "n >= 8").replace("count * 3", "i").replace("count += 1", "count += 1 + i * (i - 3)"),
          "batches", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    series_step = batches.replace("count * 3", "i").replace("count += 1", "count += i")
    check(series_step.replace("result == (n + 2) // 3", "2 * result == 3 * ((n + 2) // 3) * (((n + 2) // 3) - 1)"),
          "batches", "PROVED", induction)
    for code in (batches, backwards):
        narrow = code.replace("Int", "UInt[32]").replace("var count =", "var count: UInt[32] =")
        check(narrow.replace("n >= 0", "n <= 4294967293"), "batches", "PROVED", induction)
    # A huge stride reaches the last UInt[32] batch within the replay budget.
    wide_step = batches.replace("3", "1000000000").replace("n + 2", "n + 999999999")
    wide_step = wide_step.replace("Int", "UInt[32]").replace("var count =", "var count: UInt[32] =")
    check(wide_step, "batches", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(wide_step.replace("n >= 0", "n <= 3294967296"), "batches", "PROVED", induction)
    counter = """function repeat(n: Int, x: Int) -> Int:
    requires 0 <= n
    ensures result == n * x
    var y = 0
    var i = 0
    while i < n:
        i += 1
        y += x
    return y
"""
    check(counter, "repeat", "PROVED", induction)
    check(counter.replace("i += 1", "i -= 1"), "repeat", "E_PROOF_UNKNOWN")
    check(counter.replace("i += 1", "i += 0"), "repeat", "E_PROOF_UNKNOWN")
    check(counter.replace("i < n", "i <= n"), "repeat", "E_COUNTEREXAMPLE", "(0, 1): E_POSTCONDITION")
    check(counter.replace("i += 1", "i += 1 + i * (i - 1)"), "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    countdown = counter.replace("i = 0", "i = n").replace("i < n", "i > 0").replace("i += 1", "i -= 1")
    check(countdown, "repeat", "PROVED", induction)
    # The ranking expression is the difference of the guard operands.
    blocks = """function blocks(size: Int) -> Int:
    requires size >= 0
    ensures result == (size + 3) // 4
    var index = 0
    var count = 0
    while index < size:
        assert index == 4 * count
        index += 4
        count += 1
    return count
"""
    check(blocks, "blocks", "PROVED", induction)
    check(blocks.replace("size >= 0", "size >= -3"), "blocks", "PROVED", induction)
    check(blocks.replace("index < size", "index <= size").replace("size + 3", "size + 4"),
          "blocks", "PROVED", induction)
    check(blocks.replace("index < size", "index <= size"), "blocks", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    descending = blocks.replace("index = 0", "index = size").replace("index < size", "index > 0")
    descending = descending.replace("index == 4", "index == size - 4").replace("index +=", "index -=")
    check(descending, "blocks", "PROVED", induction)
    meeting = blocks.replace("var index = 0", "var index = 0\n    var right = size")
    meeting = meeting.replace("index < size", "index < right").replace("index == 4 * count", "index == count")
    meeting = meeting.replace("index += 4", "index += 1\n        right -= 3")
    check(meeting, "blocks", "PROVED", induction)
    check(meeting.replace("right -= 3", "right += 1"), "blocks", "E_PROOF_UNKNOWN")
    check(meeting.replace("right -= 3", "right -= 2"), "blocks", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(blocks.replace("index < size", "index < size + count").replace("size + 3) // 4", "size + 2) // 3"),
          "blocks", "PROVED", induction)
    changing = blocks.replace("size >= 0", "size >= 9").replace("index += 4", "index += 4 + count")
    check(changing, "blocks", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    param = blocks.replace("size: Int", "size: Int, stride: Int").replace("size >= 0", "size >= 0\n    requires stride == 4")
    param = param.replace("index += 4", "index += stride").replace("index == 4", "index == stride")
    check(param, "blocks", "PROVED", induction)
    check(param.replace("stride == 4", "stride > 0"), "blocks", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # A nonzero test is equivalent to a positive distance only if the
    # updates cannot jump over zero. Never run the divergent variants.
    exact = blocks.replace("index < size", "index != 4 * size").replace("(size + 3) // 4", "size")
    check(exact, "blocks", "PROVED", induction)
    check(exact.replace("index != 4 * size", "4 * size != index"), "blocks", "PROVED", induction)
    check(exact.replace("index != 4 * size", "index != 4 * size + 1"), "blocks", "E_PROOF_UNKNOWN")
    check(blocks.replace("index < size", "index != size"), "blocks", "E_PROOF_UNKNOWN")
    check(exact.replace("index += 4", "index -= 4").replace("index == 4", "index == -4"),
          "blocks", "E_PROOF_UNKNOWN")
    # Unlike a Range cursor the final explicit increment is checked.
    limit = blocks.replace("Int", "UInt[32]").replace("var index =", "var index: UInt[32] =")
    limit = limit.replace("var count =", "var count: UInt[32] =").replace("result == (size + 3) // 4", "result <= 4")
    limit = limit.replace("index += 4", "index += 1000000000").replace("index == 4", "index == 1000000000")
    check(limit.replace("size >= 0", "size <= 4000000000"), "blocks", "PROVED", induction)
    check(limit.replace("size >= 0", "size <= 4000000001"), "blocks", "E_COUNTEREXAMPLE", "(4000000001): E_OVERFLOW")
    # Branch facts last for one path. All returns to the loop header
    # must preserve the proposed invariant, including continue edges.
    branched = """function count(n: Int, cut: Int) -> Int:
    requires 0 <= cut and cut <= n
    ensures result == n
    var total = 0
    for i in range(n):
        if i < cut:
            assert i + 1 <= cut
            total += 1
            continue
        assert i >= cut
        total += 1
    return total
"""
    check(branched, "count", "PROVED", induction)
    check(branched.replace("Int", "UInt[32]").replace("var total =", "var total: UInt[32] ="),
          "count", "PROVED", induction)
    check(branched.replace("i + 1 <= cut", "i + 1 < cut"), "count", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(branched.replace("i >= cut", "i > cut"), "count", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(branched.replace("total += 1", "total += 2", 1), "count", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(branched.replace("    return total", "    assert cut < n\n    return total"),
          "count", "E_COUNTEREXAMPLE", "E_ASSERT")
    diamond = branched.replace("            continue\n        assert i >= cut\n        total += 1",
                               "        else:\n            assert i >= cut\n            total += 1")
    check(diamond, "count", "PROVED", induction)
    check(diamond.replace("i >= cut", "i > cut"), "count", "E_COUNTEREXAMPLE", "E_ASSERT")
    reset = branched.replace("i < cut", "i == cut").replace("i + 1 <= cut", "i == cut").replace("i >= cut", "i != cut")
    reset = reset.replace("total += 1", "total = cut + 1", 1)
    check(reset, "count", "PROVED", induction)
    check(reset.replace("cut + 1", "cut + 2"), "count", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    rare = reset.replace("n: Int, cut: Int", "n: Int").replace("0 <= cut and cut <= n", "n >= 0").replace("cut", "77")
    check(rare, "count", "PROVED", induction)
    check(rare.replace("77 + 1", "77 + 2"), "count", "E_COUNTEREXAMPLE", "(78): E_POSTCONDITION")
    check(rare.replace("i == 77:", "i == 77 or i == 78:"), "count", "E_COUNTEREXAMPLE", "E_ASSERT")
    second_pass = """from std import iter

function count(n: Int) -> Int:
    requires n >= 0
    ensures iter.all(range(n), i => i < result)
    var total = 0
    for i in range(n):
        if i == 77:
            total = 78
            continue
        total += 1
    return total
"""
    check(second_pass, "count", "PROVED")
    check(second_pass.replace("total = 78", "total = 77"), "count", "E_COUNTEREXAMPLE", "(78): E_POSTCONDITION")
    by_hand = branched.replace("for i in range(n):", "var i = 0\n    while i < n:")
    by_hand = by_hand.replace("            continue", "            i += 1\n            continue")
    by_hand = by_hand.replace("    return total", "        i += 1\n    return total")
    check(by_hand, "count", "PROVED", induction)
    check(by_hand.replace("            i += 1\n", ""), "count", "E_PROOF_UNKNOWN")
    check(by_hand.replace("            i += 1", "            i += 2"), "count", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    series = """function series(n: Int) -> Int:
    requires n >= 0
    ensures 2 * result == n * (n - 1)
    var total = 0
    for i in range(n):
        total += i
    return total
"""
    check(series, "series", "PROVED", induction)
    check(series.replace("range(n)", "range(n, 0, -1)").replace("n - 1", "n + 1"),
          "series", "PROVED", induction)
    check(series.replace("2 * result == n * (n - 1)", "result == n * n").replace("total += i", "total += 2 * i + 1"),
          "series", "PROVED", induction)
    check(series.replace("n - 1", "n + 1"), "series", "E_COUNTEREXAMPLE", "(1): E_POSTCONDITION")
    check("""function fixed(n: Int) -> Int:
    requires n >= 0
    ensures result == n
    var acc: UInt[32] = 0
    for i in range(n):
        acc += 1
    return n
""", "fixed", "E_PROOF_UNKNOWN")

    # Every intermediate machine operation must agree with the
    # mathematical recurrence, even if subsequent arithmetic cancels it.
    machine = """function count(n: UInt[64]) -> UInt[64]:
    ensures result == n
    var y: UInt[64] = 0
    for i in range(n):
        y += 1
    return y
"""
    for t in ("UInt[17]", "UInt[32]", "UInt[64]", "UInt[128]", "Wrapping[UInt[32]]", "Saturating[UInt[32]]"):
        check(machine.replace("UInt[64]", t), "count", "PROVED", induction)
    signed = machine.replace("UInt[64]", "Int[32]")
    check(signed, "count", "E_COUNTEREXAMPLE", "(-1): E_POSTCONDITION")
    check(signed.replace("    ensures", "    requires n >= 0\n    ensures"), "count", "PROVED", induction)
    check(machine.replace("y += 1", "y -= 1\n        y += 2"),
          "count", "E_COUNTEREXAMPLE", "(1): E_OVERFLOW")
    for unsafe in (machine.replace("y += 1", "y += 2\n        y -= 1"),
                   machine.replace("result == n", "result + 1 == n + 1")):
        check(unsafe, "count", "E_PROOF_UNKNOWN")
        check(unsafe.replace("    ensures", "    requires n < 18446744073709551615\n    ensures"),
              "count", "PROVED", induction)
    check(machine.replace("    ensures", "    requires n + 1 > n\n    ensures"),
          "count", "E_COUNTEREXAMPLE", "(18446744073709551615): E_OVERFLOW")
    check("""function down(n: UInt[64]) -> UInt[64]:
    ensures result == 0
    var y = n
    while y > 0:
        y -= 1
    return y
""", "down", "PROVED", induction)
    signed_distance = """function distance(n: Int[32]) -> Int[32]:
    requires n > -2147483648
    requires n <= 0
    ensures result == -n
    var y: Int[32] = 0
    for i in range(n, 0):
        y += 1
    return y
"""
    check(signed_distance, "distance", "PROVED", induction)
    check(signed_distance.replace("    requires n > -2147483648\n", ""), "distance", "E_PROOF_UNKNOWN")
    span = """function distance(low: UInt[64], high: UInt[64]) -> UInt[64]:
    requires low <= high
    ensures result == high - low
    var y: UInt[64] = 0
    for i in range(low, high):
        y += 1
    return y
"""
    check(span, "distance", "PROVED", induction)
    check(span.replace("range(low, high)", "range(high, low, -1)"), "distance", "PROVED", induction)
    signed_span = span.replace("UInt[64]", "Int[64]")
    check(signed_span, "distance", "E_PROOF_UNKNOWN")
    check(signed_span.replace("requires low", "requires low >= 0 and low"), "distance", "PROVED", induction)
    step_count = """function step(i: UInt[32], n: UInt[32]) -> UInt[32]:
    requires i < n
    ensures result == i + 1
    return i + 1

function count(n: UInt[32]) -> UInt[32]:
    ensures result == n
    var y: UInt[32] = 0
    while y < n:
        y = step(y, n)
    return y
"""
    check(step_count, "count", "PROVED", induction)
    check(step_count.replace("return i + 1", "return (i + 2) - 1"), "count", "E_PROOF_UNKNOWN")
    check(step_count.replace("return i + 1", "return (i - 1) + 2"),
          "count", "E_COUNTEREXAMPLE", "(1): E_OVERFLOW")
    advance = """function advance(offset: UInt[64], size: UInt[64], capacity: UInt[64]) -> UInt[64]:
    requires offset <= capacity
    requires size <= capacity - offset
    ensures result == offset + size
    ensures result <= capacity
    var end = offset
    for i in range(size):
        end += 1
    return end
"""
    check(advance, "advance", "PROVED", induction)
    check(advance.replace("    requires size", "    requires size > 1\n    requires size"),
          "advance", "PROVED", induction)
    check(advance.replace("    requires size", "    requires offset == capacity\n    requires size > 1\n    requires size"),
          "advance", "E_PROOF_UNKNOWN")
    check(advance.replace("size <= capacity - offset", "size + offset <= capacity"),
          "advance", "E_COUNTEREXAMPLE", "(1, 18446744073709551615, 1): E_OVERFLOW")
    check(advance.replace("    requires offset <= capacity\n", ""), "advance", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(advance.replace("    requires size <= capacity - offset\n", ""),
          "advance", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(advance.replace("end += 1", "end += 2\n        end -= 1"),
          "advance", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    # Both cursors advance by size, but are bounded by different inputs.
    transfer = """function transfer(src: UInt[64], dst: UInt[64], size: UInt[64], available: UInt[64], capacity: UInt[64]) -> UInt[64]:
    requires src <= available
    requires dst <= capacity
    requires size <= available - src
    requires size <= capacity - dst
    ensures result == dst + size
    var read_pos = src
    var write_pos = dst
    for i in range(size):
        assert read_pos < available
        assert write_pos < capacity
        read_pos += 1
        write_pos += 1
    return write_pos
"""
    for t in ("UInt[17]", "UInt[32]", "UInt[64]", "UInt[128]"):
        check(transfer.replace("UInt[64]", t), "transfer", "PROVED", induction)
    check(transfer.replace("    requires size <= available - src\n", ""),
          "transfer", "E_COUNTEREXAMPLE", "(0, 0, 1, 0, 1): E_ASSERT")
    check(transfer.replace("    requires size <= capacity - dst\n", ""),
          "transfer", "E_COUNTEREXAMPLE", "(0, 0, 1, 1, 0): E_ASSERT")
    for guard in ("src <= available", "dst <= capacity"):
        check(transfer.replace("    requires " + guard + "\n", ""),
              "transfer", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(transfer.replace("    ensures", "    requires size >= 2\n    ensures"),
          "transfer", "PROVED", induction)
    check(transfer.replace("    ensures", "    requires size >= 2\n    requires dst == capacity\n    ensures"),
          "transfer", "E_PROOF_UNKNOWN")
    check(transfer.replace("read_pos += 1", "read_pos += 2"),
          "transfer", "E_COUNTEREXAMPLE", "E_ASSERT")
    cascade = """function end_pos(offset: UInt[64], size: UInt[64], mid: UInt[64], trailer: UInt[64], cap: UInt[64]) -> UInt[64]:
    requires offset <= mid
    requires size <= mid - offset
    requires trailer <= cap
    requires mid <= cap - trailer
    ensures result == offset + size
    ensures result + trailer <= cap
    var pos = offset
    for i in range(size):
        assert pos + trailer < cap
        pos += 1
    return pos
"""
    check(cascade, "end_pos", "PROVED", induction)
    check(cascade.replace("    requires mid <= cap - trailer\n", ""),
          "end_pos", "E_COUNTEREXAMPLE")
    check(cascade.replace("pos + trailer < cap", "pos + trailer + 1 < cap"),
          "end_pos", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(cascade.replace("    requires trailer <= cap\n", ""),
          "end_pos", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    rounded = """function repeat(n: Int, x: Int, y: Int) -> Int:
    requires n >= 0
    requires 2 * x - y >= 1
    requires y >= 0
    ensures result == n * x
    var acc = 0
    for i in range(n):
        assert x >= 1
        acc += x
    return acc
"""
    check(rounded, "repeat", "PROVED", induction)
    check(rounded.replace("2 * x - y >= 1", "2 * x - y >= 0"),
          "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(rounded.replace("2 * x - y >= 1", "2 * x - y >= 1 and 2 * x - y <= 1")
          .replace("assert x >= 1", "assert 2 * x - y == 1"), "repeat", "PROVED", induction)
    # Project out y, then round the negative constant down. Exercise
    # both power-of-two and general divisors beyond a machine word.
    for scale in (4, 7, 1 << 80, (1 << 80) + 1):
        scaled = rounded.replace("2 * x - y >= 1", f"{scale} * x - y >= {scale + 1}")
        scaled = scaled.replace("assert x >= 1", "assert x >= 2")
        check(scaled, "repeat", "PROVED", induction)
        check(scaled.replace(f"- y >= {scale + 1}", f"- y >= {scale}"),
              "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
    # The exact lower bound on x is ceil((c+b*v)/a). Independently
    # validate each reported input, including the loop-entry condition.
    rng = random.Random(1025)
    for case in range(160):
        a = rng.choice([1, 2, 4, 5, 8, 2**75, 2**75 + 1])
        b = rng.choice([1, 2, 3, 7, 2**70])
        c = rng.randrange(-6, 7)
        v = rng.randrange(-4, 5)
        bound = (c + b*v + a - 1) // a + case % 2
        code = rounded.replace("2 * x - y >= 1", f"{a} * x - {b} * y >= {c}")
        code = code.replace("requires y >= 0", f"requires y >= {v}").replace("assert x >= 1", f"assert x >= {bound}")
        if case % 2 == 0:
            check(code, "repeat", "PROVED", induction)
        else:
            report = check(code, "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
            match = re.search(r"counterexample \((-?\d+), (-?\d+), (-?\d+)\): E_ASSERT", report)
            assert match, report
            n, x, y = map(int, match.groups())
            assert n > 0 and a*x - b*y >= c and y >= v and x < bound, (code, report)
    # A rational point (x = 1/2) is not a legal integer input. A
    # contradictory disjunct may be skipped only with a proof of emptiness.
    impossible = "2 * x >= 1 and 2 * x <= 1"
    check(rounded.replace("2 * x - y >= 1", impossible).replace("        assert x >= 1\n", ""),
          "repeat", "E_PROOF_UNKNOWN")
    check(rounded.replace("2 * x - y >= 1", f"({impossible}) or x >= 1"),
          "repeat", "PROVED", induction)
    check(rounded.replace("2 * x - y >= 1", f"({impossible}) or x >= 0"),
          "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Reconstruction may fail for nonunit pivots. Never exclude the
    # entire path just because the first chosen coordinates do not fit.
    check(rounded.replace("2 * x - y >= 1", "2 * x - 3 * y == 1")
          .replace("assert x >= 1", "assert x < 2"), "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")

    # At y = 0 there is no integral x. Restoring y = 1 gives x = 2.
    check(rounded.replace("2 * x - y >= 1", "2 * x - 3 * y == 1"),
          "repeat", "PROVED", induction)
    check(rounded.replace("2 * x - y >= 1", "x + 2 * y >= 0")
          .replace("requires y >= 0", "requires 2 * x - y >= 5\n    requires 2 * x + y <= 5")
          .replace("assert x >= 1", "assert y <= 0"), "repeat", "PROVED", induction)

    copy_block = """function copy_block(source: Array[UInt[8], 8], target: Array[UInt[8], 12], src: UInt[64], dst: UInt[64], size: UInt[64]) -> Array[UInt[8], 12]:
    requires src <= source.length()
    requires dst <= target.length()
    requires size <= source.length() - src
    requires size <= target.length() - dst
    var out = target
    for i in range(size):
        out[dst + i] = source[src + i]
    return out
"""
    check(copy_block, "copy_block", "PROVED", "array bounds")
    reverse = """function reverse(data: Array[UInt[8], 4096]) -> Array[UInt[8], 4096]:
    var out = data
    for i in range(data.length()):
        out[i] = data[data.length() - 1 - i]
    return out
"""
    check(reverse, "reverse", "PROVED", "array bounds")
    lookup = """function lookup(table: Array[UInt[8], 256], keys: Array[UInt[8], 8]) -> Array[UInt[8], 8]:
    var out = keys
    for i in range(keys.length()):
        out[i] = table[keys[i]]
    return out
"""
    check(lookup, "lookup", "PROVED", "array bounds")
    guarded = """function guarded(data: Array[Int, 8], idx: Int) -> Int:
    if idx < 0:
        return 0
    if idx >= 8:
        return 0
    return data[idx]
"""
    check(guarded, "guarded", "PROVED", "array bounds")
    set_at = """function set_at(data: Array[Int, 8], idx: Int, x: Int) -> Array[Int, 8]:
    requires idx >= 0 and idx < 8
    var out = data
    out[idx] = x
    return out
"""
    check(set_at, "set_at", "PROVED", "array bounds")
    read_at = """function read_at(data: Array[UInt[8], 8], index: Int) -> UInt[8]:
    requires index >= 0
    requires index < 8
    return data[index]
"""
    check(read_at, "read_at", "PROVED", "array bounds")
    for guard in ("source.length() - src", "target.length() - dst"):
        check(copy_block.replace(f"    requires size <= {guard}\n", ""),
              "copy_block", "E_COUNTEREXAMPLE", "E_INDEX")
    check(copy_block.replace("    requires src <= source.length()\n", ""),
          "copy_block", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    post = copy_block.replace("var out", "ensures result.length() == target.length()\n    var out")
    check(post, "copy_block", "PROVED", "and MIR contracts")
    check(post.replace("==", "!="), "copy_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    helper = """function get_byte(data: Array[UInt[8], 8], i: UInt[64]) -> UInt[8]:
    requires i < data.length()
    return data[i]

""" + copy_block.replace("source[src + i]", "get_byte(source, src + i)")
    check(helper, "copy_block", "PROVED")
    check(helper.replace("requires i <", "requires i + 1 <"), "copy_block", "E_COUNTEREXAMPLE", "E_PRECONDITION")
    check(reverse.replace("- 1 - i", "- i"), "reverse", "E_PROOF_UNKNOWN")
    check(lookup.replace("256", "255"), "lookup", "E_COUNTEREXAMPLE", "255)): E_INDEX")
    check(lookup.replace("UInt[8]", "Int[8]"), "lookup", "E_COUNTEREXAMPLE", "E_INDEX")
    check(set_at.replace("idx <", "idx <="), "set_at", "E_COUNTEREXAMPLE", "E_INDEX")
    check(read_at.replace("    requires index >= 0\n", ""), "read_at", "E_COUNTEREXAMPLE", "E_INDEX")
    check(read_at.replace(", 8]", ", 0]"), "read_at", "E_COUNTEREXAMPLE", "E_INDEX")
    # Probes are not evidence about the contents of arbitrary arrays.
    opaque = read_at.replace("return data", "ensures result != 42\n    return data")
    check(opaque, "read_at", "E_PROOF_UNKNOWN")
    check(opaque.replace("!= 42", "== 0"), "read_at", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    swap = """function swap(data: Array[UInt[8], 8], i: Int, j: Int, k: Int) -> Array[UInt[8], 8]:
    requires 0 <= i and i < 8
    requires 0 <= j and j < 8
    requires 0 <= k and k < 8
    requires i != j
    requires k != i and k != j
    ensures result[i] == data[j]
    ensures result[j] == data[i]
    ensures result[k] == data[k]
    var out = data
    out[i] = data[j]
    out[j] = data[i]
    return out
"""
    check(swap, "swap", "PROVED", "and MIR contracts")
    twice = """function set_at(data: Array[Int, 8], idx: Int, x: Int) -> Array[Int, 8]:
    requires idx >= 0 and idx < 8
    ensures result[idx] == x
    var out = data
    out[idx] = x
    return out

function twice(data: Array[Int, 8], i: Int, j: Int, x: Int) -> Array[Int, 8]:
    requires 0 <= i and i < 8
    requires i == j
    ensures result[i] == x + 1
    return set_at(set_at(data, i, x), j, x + 1)
"""
    check(twice, "twice", "PROVED", "and MIR contracts")
    observed = """function copy_block(source: Array[UInt[8], 8], target: Array[UInt[8], 12], src: UInt[64], dst: UInt[64], size: UInt[64], pos: UInt[64]) -> Array[UInt[8], 12]:
    requires src <= source.length()
    requires dst <= target.length()
    requires size <= source.length() - src
    requires size <= target.length() - dst
    requires pos < size
    ensures result[dst + pos] == source[src + pos]
    var out = target
    for i in range(size):
        out[dst + i] = source[src + i]
    return out
"""
    check(observed, "copy_block", "PROVED", "and MIR contracts")
    whole = """function copy_bytes(source: Array[UInt[8], 4096], target: Array[UInt[8], 4096]) -> Array[UInt[8], 4096]:
    ensures result == source
    var out = target
    for i in range(source.length()):
        out[i] = source[i]
    return out
"""
    check(whole, "copy_bytes", "PROVED", "and MIR contracts")
    check(swap.replace("out[j] = data", "out[j] = out"), "swap", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(swap.replace("    requires k != i and k != j\n", ""), "swap", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(twice.replace("requires i == j", "requires 0 <= j and j < 8"),
          "twice", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(copy_block.replace("    return out", "        assert out[dst + i] == source[src + i]\n    return out"),
          "copy_block", "PROVED")
    outside = observed.replace("result[dst + pos] == source[src + pos]", "result[pos] == target[pos]")
    for condition in ("pos < dst", "pos >= dst + size and pos < 12"):
        check(outside.replace("pos < size", condition), "copy_block", "PROVED")
    check(outside.replace("pos < size", "pos <= dst and pos < 12"),
          "copy_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    for wrong in (observed.replace("source[src + i]", "source[src]"),
                  observed.replace("out[dst + i]", "out[dst]"),
                  observed.replace("source[src + i]", "out[dst + i]"),
                  observed.replace("    return out", "        out[dst + i] = 0\n    return out")):
        check(wrong, "copy_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(reverse.replace("var out", "ensures result[0] == data[4095]\n    var out"), "reverse", "PROVED")
    check(whole.replace("source[i]", "source[4095 - i]"), "copy_bytes", "E_PROOF_UNKNOWN")
    small = whole.replace("4096", "8")
    check(small.replace("[i]", "[7 - i]"), "copy_bytes", "PROVED")
    unchanged = small.replace("result == source", "result == target")
    for store in ("out[i] = out[i]", "out[0] = target[7 - i]", "out[0] = target[0]"):
        check(unchanged.replace("out[i] = source[i]", store), "copy_bytes", "PROVED")
    check(unchanged.replace("out[i] = source[i]", "out[0] = target[i]"),
          "copy_bytes", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    last = small.replace("result == source", "result[0] == source[7]").replace("out[i]", "out[0]")
    check(last, "copy_bytes", "PROVED")
    check(last.replace("range(source.length())", "range(0)"), "copy_bytes", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(small.replace("result == source", "result[5] == source[0]").replace("source[i]", "source[0]"),
          "copy_bytes", "PROVED")
    for wrong in (small.replace("source[i]", "source[7 - i]"),
                  small.replace("range(source.length())", "range(source.length() - 1)"),
                  small.replace("out[i] = source[i]", "out[i] = out[i]"),
                  small.replace("result == source", "result == target")):
        check(wrong, "copy_bytes", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # Two unseen values may coincide. Different origins cannot prove inequality.
    check(read_at.replace("return data", "ensures result != data[0]\n    return data"),
          "read_at", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    pairs = """function copy_pairs(source: Array[UInt[8], 8], target: Array[UInt[8], 8]) -> Array[UInt[8], 8]:
    ensures result == source
    var out = target
    for i in range(4):
        out[2 * i] = source[2 * i]
        out[2 * i + 1] = source[2 * i + 1]
    return out
"""
    check(pairs, "copy_pairs", "PROVED", "and MIR contracts")
    strided = pairs.replace("range(4)", "range(0, 8, 2)").replace("2 * i", "i")
    check(strided, "copy_pairs", "PROVED")
    check(strided.replace("0, 8, 2", "0, 7, 2"), "copy_pairs", "PROVED")
    check(strided.replace("0, 8, 2", "6, -1, -2"), "copy_pairs", "PROVED")
    check(strided.replace("0, 8, 2", "0, 6, 2"), "copy_pairs", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(strided.replace("0, 8, 2", "0, 9, 2"), "copy_pairs", "E_COUNTEREXAMPLE", "E_INDEX")
    by_hand = strided.replace("for i in range(0, 8, 2):", "var i = 0\n    while i < 8:")
    by_hand = by_hand.replace("    return out", "        i += 2\n    return out")
    check(by_hand, "copy_pairs", "PROVED")
    check(by_hand.replace("i < 8", "i != 8"), "copy_pairs", "PROVED")
    check(by_hand.replace("i < 8", "i <= 8"), "copy_pairs", "E_COUNTEREXAMPLE", "E_INDEX")
    conditional_copy = """function copy_prefix(source: Array[UInt[8], 8], target: Array[UInt[8], 12], length: UInt[64]) -> Array[UInt[8], 12]:
    requires 0 <= length and length <= 8
    var out = target
    for i in range(target.length()):
        if i >= length:
            continue
        out[i] = source[i]
    return out
"""
    check(conditional_copy, "copy_prefix", "PROVED", "array bounds")
    check(conditional_copy.replace("i >= length", "i > length"), "copy_prefix", "E_COUNTEREXAMPLE", "E_INDEX")
    # Sampling the first two stores cannot justify a whole-array copy.
    skipped = strided.replace("        out[i] =", "        if i == 6:\n            continue\n        out[i] =")
    check(skipped, "copy_pairs", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # Resolve each cell through the unique iteration and every branch
    # still possible there. An unchanged path reads the original cell.
    join = """from std import iter

function join_bytes(left: Array[UInt[8], 4], right: Array[UInt[8], 3]) -> Array[UInt[8], 7]:
    ensures iter.all(range(left.length()), i => result[i] == left[i])
    ensures iter.all(range(right.length()), i => result[left.length() + i] == right[i])
    var out: Array[UInt[8], 7] = Array(0, 0, 0, 0, 0, 0, 0)
    for i in range(out.length()):
        if i < left.length():
            out[i] = left[i]
            continue
        out[i] = right[i - left.length()]
    return out
"""
    check(join, "join_bytes", "PROVED", "and MIR contracts")
    check(join.replace("            continue\n        out", "        else:\n            out"),
          "join_bytes", "PROVED")
    store = "out[i] = left[i]"
    check(join.replace(store, "out[i] = left[0]\n            " + store), "join_bytes", "PROVED")
    check(join.replace(store, "out[i] = left[4]\n            " + store),
          "join_bytes", "E_COUNTEREXAMPLE", "E_INDEX")
    for broken in (join.replace(store, store + "\n            out[i] = left[0]"),
                   join.replace(store, "out[i] = left[3 - i]"),
                   join.replace("right[i - left.length()]", "right[0]"),
                   join.replace("    return out", "    out[5] = 0\n    return out"),
                   join.replace("if i <", "if i == 2:\n            continue\n        if i <"),
                   join.replace(store, store + "\n            out[0] = left[i]")):
        check(broken, "join_bytes", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    prefix_copy = """from std import iter

function prefix(source: Array[UInt[8], 12], target: Array[UInt[8], 12], cut: UInt[64]) -> Array[UInt[8], 12]:
    requires cut <= target.length()
    ensures iter.all(range(cut), i => result[i] == source[i])
    ensures iter.all(range(cut, target.length()), i => result[i] == target[i])
    var out = target
    for i in range(target.length()):
        if i >= cut:
            continue
        out[i] = source[i]
    return out
"""
    check(prefix_copy, "prefix", "PROVED")
    check(prefix_copy.replace("12", "65536"), "prefix", "PROVED")
    reverse_prefix = prefix_copy.replace("for i in range(target.length()):",
                                         "for j in range(target.length(), 0, -1):\n        var i = j - 1")
    check(reverse_prefix, "prefix", "PROVED")
    changed = prefix_copy.replace("    var out = target", "    var data = source\n    var out = target")
    changed = changed.replace("out[i] = source[i]", "out[i] = data[i]\n        data[1] = 0")
    for broken in (prefix_copy.replace("i >= cut", "i > cut"),
                   reverse_prefix.replace("i >= cut", "i > cut"),
                   prefix_copy.replace("continue", "out[i] = source[i]\n            continue"),
                   prefix_copy.replace("    var out = target", "    var out = target\n    out[9] = 0"),
                   changed):
        check(broken, "prefix", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(changed.replace("12", "65536"), "prefix", "E_PROOF_UNKNOWN")

    # A mutable source still supplies its original cell when no earlier
    # iteration can have touched the read position. Check every store.
    consumed = changed.replace("data[1] = 0", "data[i] = 0")
    check(consumed, "prefix", "PROVED")
    check(consumed.replace("data[i] = 0", "data[i] = 0\n        data[0] = 0"), "prefix", "PROVED")
    cross_path = consumed.replace("data[i] = 0", "if i == 0:\n            data[0] = 0")
    check(cross_path, "prefix", "PROVED")
    for broken in (cross_path.replace("data[0] = 0", "data[1] = 0"),
                   consumed.replace("data[i] = 0", "data[1] = 0\n        data[i] = 0"),
                   consumed.replace("data[i] = 0", "data[i] = 0\n        data[1] = 0"),
                   consumed.replace("data[i] = 0", "data = target"),
                   consumed.replace("out[i] = data[i]\n        data[i] = 0", "data[i] = 0\n        out[i] = data[i]")):
        check(broken, "prefix", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    shift = """from std import iter

function shift(data: Array[UInt[8], 12], gap: UInt[64]) -> Array[UInt[8], 12]:
    requires gap <= data.length()
    ensures iter.all(range(gap), i => result[i] == data[i])
    ensures iter.all(range(gap, data.length()), i => result[i] == data[i - gap])
    var out = data
    for j in range(data.length(), 0, -1):
        var i = j - 1
        if i < gap:
            continue
        out[i] = out[i - gap]
    return out
"""
    check(shift, "shift", "PROVED")
    check(shift.replace("12", "65536"), "shift", "PROVED")
    forward = shift.replace("for j in range(data.length(), 0, -1):\n        var i = j - 1",
                            "for i in range(data.length()):")
    check(forward, "shift", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(forward.replace("12", "65536"), "shift", "E_PROOF_UNKNOWN")
    check(forward.replace("gap <= data.length()", "gap >= 6 and gap <= data.length()"), "shift", "PROVED")
    check(shift.replace("out[i] = out[i - gap]", "out[i] = 0\n        out[i] = out[i - gap]"),
          "shift", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # Both the reader's upper limit and the writer's lower limit matter.
    window_copy = """from std import iter

function window(data: Array[UInt[8], 12], gap: UInt[64]) -> Array[UInt[8], 12]:
    requires gap <= 6
    ensures iter.all(range(gap), i => result[i] == data[i])
    ensures iter.all(range(gap, 2 * gap), i => result[i] == data[i - gap])
    ensures iter.all(range(2 * gap, data.length()), i => result[i] == data[i])
    var out = data
    for i in range(data.length()):
        if i < gap or i >= 2 * gap:
            continue
        out[i] = out[i - gap]
    return out
"""
    check(window_copy, "window", "PROVED")
    check(window_copy.replace("12", "65536").replace("gap <= 6", "gap <= 32768"), "window", "PROVED")
    check(window_copy.replace("i >= 2 * gap", "i > 2 * gap"), "window", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    padded = """from std import iter

function shift(data: Array[UInt[8], 12], gap: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires gap <= data.length()
    ensures iter.all(range(gap), i => result[i] == fill)
    ensures iter.all(range(gap, data.length()), i => result[i] == data[i - gap])
    var out = data
    for j in range(data.length(), 0, -1):
        var i = j - 1
        if i < gap:
            out[i] = fill
            continue
        out[i] = out[i - gap]
    return out
"""
    check(padded, "shift", "PROVED")
    check(padded.replace("12", "65536"), "shift", "PROVED")
    check(padded.replace("== fill", "== 0").replace("out[i] = fill", "out[i] = 0"), "shift", "PROVED")
    check(padded.replace("out[i] = fill", "out[i] = 0"), "shift", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    unsafe = padded.replace("out[i] = fill", "out[i] = fill + 1 - 1")
    check(unsafe, "shift", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(unsafe.replace("    ensures", "    requires fill < 255\n    ensures", 1), "shift", "PROVED")

    ramp = """from std import iter

function ramp(data: Array[Int, 12], base: Int) -> Array[Int, 12]:
    ensures iter.all(range(12), i => result[i] == base + i * i)
    var out = data
    for i in range(12):
        out[i] = base + i * i
    return out
"""
    mixed = """from std import iter

function mixed(data: Array[Int, 12], base: Int) -> Array[Int, 12]:
    ensures iter.all(range(6), i => result[2 * i] == data[i])
    ensures iter.all(range(6), i => result[2 * i + 1] == base + i * i)
    var out = data
    for i in range(6):
        out[2 * i] = data[i]
        out[2 * i + 1] = base + i * i
    return out
"""
    for code, name, size in ((ramp, "ramp", 12), (mixed, "mixed", 6)):
        check(code, name, "PROVED")
        reverse = code.replace(f"for i in range({size}):", f"for i in range({size - 1}, -1, -1):")
        check(reverse, name, "PROVED")
        check(reverse.replace("= base + i * i\n", "= base + i\n"), name, "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(ramp.replace("for i in range(12):", """for i in range(11, -1, -1):
        if i >= 7:
            out[i] = base + i * i
            continue"""), "ramp", "PROVED")
    fixed = ramp.replace("result[i]", "result[0]").replace("== base + i * i", "== base + 121").replace("out[i]", "out[0]")
    check(fixed, "ramp", "PROVED")
    check(fixed.replace("121", "100"), "ramp", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    pad = """from std import iter

function pad(data: Array[UInt[8], 12], size: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires size <= data.length()
    ensures iter.all(range(size), i => result[i] == data[i])
    ensures iter.all(range(size, data.length()), i => result[i] == fill)
    var out: Array[UInt[8], 12] = array.fill(fill)
    for i in range(size):
        out[i] = data[i]
    return out
"""
    check(pad, "pad", "PROVED")
    check(pad.replace("12", "65536"), "pad", "PROVED")
    zero = pad.replace("== fill", "== 0").replace("array.fill(fill)", "array.fill(0)")
    check(zero, "pad", "PROVED")
    reverse_pad = pad.replace("range(size):", "range(size, 0, -1):").replace("out[i] = data[i]", "out[i - 1] = data[i - 1]")
    check(reverse_pad, "pad", "PROVED")
    skipped = pad.replace("range(size):", "range(data.length()):\n        if i >= size:\n            continue")
    check(skipped, "pad", "PROVED")
    check(skipped.replace("i >= size", "i > size"), "pad", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(pad.replace("array.fill(fill)", "array.fill(fill + 1 - 1)"), "pad", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    for store, error in (("out[11] = 0", "E_POSTCONDITION"), ("out[data[0] % 12] = 0", "E_POSTCONDITION"),
                         ("out[size] = fill", "E_INDEX")):
        check(pad.replace("    return out", f"    {store}\n    return out"), "pad", "E_COUNTEREXAMPLE", error)

    literal_pad = zero.replace("array.fill(0)", "Array(0,0,0,0,0,0,0,0,0,0,0,0)")
    check(literal_pad, "pad", "PROVED")
    check(literal_pad.replace("0,0,0)", "1,0,0)"), "pad", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    marker = """from std import iter

function pad(data: Array[UInt[8], 12], size: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    ensures iter.all(range(3), i => result[i] == data[i])
    ensures iter.any(range(12), i => result[i] == 77)
    var out: Array[UInt[8], 12] = Array(1,2,3,fill,fill,fill,fill,fill,9,77,9,9)
    for i in range(3):
        out[i] = data[i]
    return out

"""
    check(marker, "pad", "PROVED")
    check(marker.replace("range(3)", "range(10)"), "pad", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(marker.replace("    return out", "    out[9] = 0\n    return out"), "pad", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    segment = marker.replace("iter.any(range(12), i => result[i] == 77)", "iter.all(range(3, 8), i => result[i] == fill)")
    check(segment, "pad", "PROVED")
    # An opaque element must split the two equal runs on either side.
    check(segment.replace("fill,fill,fill,fill,fill", "fill,fill,data[1],fill,fill"), "pad",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    terminated = pad.replace("size <=", "size <").replace("    return out", "    out[size] = fill\n    return out")
    check(terminated, "pad", "PROVED")
    check(terminated.replace("size <", "size <="), "pad", "E_COUNTEREXAMPLE", "E_INDEX")
    check(terminated.replace("out[size] = fill", "out[size] = 0"), "pad", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    repeated = pad.replace("size <=", "size ==").replace("    return out", "    out[11] = data[11]\n    return out")
    check(repeated, "pad", "PROVED")
    check(repeated.replace("data[11]", "data[10]"), "pad", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    reset = """from std import iter

function reset(size: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires size <= 12
    ensures iter.all(range(12), i => result[i] == fill)
    var out: Array[UInt[8], 12] = array.fill(fill)
    for i in range(size):
        out[i] = fill
    return out
"""
    check(reset, "reset", "PROVED")
    check(reset.replace("12", "65536"), "reset", "PROVED")
    check(reset.replace("range(size)", "range(0, size, 2)"), "reset", "PROVED")
    check(reset.replace("out[i]", "out[0]"), "reset", "PROVED")
    check(reset.replace("    return out", "        out[11 - i] = fill\n    return out"), "reset", "PROVED")
    check(reset.replace("    for i", "    out[11] = fill\n    for i"), "reset", "PROVED")
    check(reset.replace("    for i", "    out[11] = 0\n    for i"), "reset", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    overflow = reset.replace("out[i] = fill", "out[i] = fill + 1 - 1")
    check(overflow, "reset", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(overflow.replace("    ensures", "    requires fill < 255\n    ensures"), "reset", "PROVED")
    # Matching the last store or the first two samples is insufficient.
    check(reset.replace("out[i] = fill", "out[i] = 0\n        out[0] = fill"), "reset", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    late = reset.replace("out[i] = fill", """if i == 2:
            out[0] = 0
            continue
        out[0] = fill""")
    check(late, "reset", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(late.replace("out[0] = 0", "out[0] = fill"), "reset", "PROVED")

    regions = """from std import iter

function reset(size: UInt[64], fill: UInt[8]) -> Array[UInt[8], 12]:
    requires size <= 12
    ensures iter.all(range(6), i => result[i] == fill)
    ensures iter.all(range(6, 12), i => result[i] == 0)
    var out: Array[UInt[8], 12] = Array(fill,fill,fill,fill,fill,fill,0,0,0,0,0,0)
    for i in range(size):
        if i >= 6:
            out[i] = 0
            continue
        out[i] = fill
    return out

"""
    check(regions, "reset", "PROVED")
    for cut in (5, 7):
        check(regions.replace("i >= 6", f"i >= {cut}"), "reset", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    pack = """from std import iter

function pack(data: Bytes) -> Bytes:
    requires data.byte_length() <= 12
    ensures result.byte_length() == 12
    ensures iter.all(range(data.byte_length()), i => result[i] == data[i])
    ensures iter.all(range(data.byte_length(), result.byte_length()), i => result[i] == 0)
    var out: Array[UInt[8], 12] = array.fill(0)
    for i in range(data.byte_length()):
        out[i] = data[i]
    return out.to_bytes()
"""
    check(pack, "pack", "PROVED", "sequence bounds")
    check(pack.replace("12", "65536"), "pack", "PROVED")
    check(pack.replace("<= 12", "<= 13"), "pack", "E_COUNTEREXAMPLE", "E_INDEX")
    check(pack.replace("data[i]\n", "data[0]\n"), "pack", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(pack.replace("array.fill(0)", "array.fill(255)"), "pack", "E_COUNTEREXAMPLE", 'b""')
    check(pack.replace("== 12", "== 11"), "pack", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(pack.replace("out.to_bytes()", "freeze(out)") + """
function freeze(buffer: Array[UInt[8], 12]) -> Bytes:
    return buffer.to_bytes()
""", "pack", "PROVED")

    snapshot = """from std import iter

function snapshot(data: Array[UInt[8], 12]) -> Bytes:
    ensures result.byte_length() == data.length()
    ensures iter.all(range(result.byte_length()), i => result[i] == data[i])
    var copy = data
    val saved = copy.to_bytes()
    copy[0] = 0
    assert saved[0] == data[0]
    return saved
"""
    check(snapshot, "snapshot", "PROVED")
    check(snapshot.replace("return saved", "return copy.to_bytes()"), "snapshot", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    for pos in ("-1", "12"):
        check(snapshot.replace("saved[0]", f"saved[{pos}]"), "snapshot", "E_COUNTEREXAMPLE", "E_INDEX")
    check(snapshot.replace("data[0]", "data[1]"), "snapshot", "E_COUNTEREXAMPLE", "E_ASSERT")

    at_byte = """function at(data: Bytes, i: UInt[64]) -> UInt[8]:
    requires i < data.byte_length()
    ensures result == data[i]
    return data[i]
"""
    check(at_byte, "at", "PROVED")
    check(at_byte.replace("i <", "i <="), "at", "E_COUNTEREXAMPLE", "E_INDEX")
    check(at_byte.replace("return data[i]", "return data[0]"), "at", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    high = r"""function high() -> Bytes:
    ensures result[0] == 255
    ensures result[1] == 0
    return b"\xff\x00"
"""
    check(high, "high", "PROVED")
    check(high.replace("255", "0"), "high", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    joined = """from std import iter

function join(a: Bytes, b: Bytes) -> Bytes:
    requires a.byte_length() <= 256
    requires b.byte_length() <= 256
    ensures result.byte_length() == a.byte_length() + b.byte_length()
    ensures iter.all(range(a.byte_length()), i => result[i] == a[i])
    ensures iter.all(range(b.byte_length()), i => result[a.byte_length() + i] == b[i])
    return a + b
"""
    check(joined, "join", "PROVED")
    check(joined.replace("a + b", "b + a"), "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(joined.replace(" + i]", " + i + 1]"), "join", "E_COUNTEREXAMPLE", "E_INDEX")

    # Exercise the actual std.fields constructor, then specify its complete output.
    fields = Path(__file__).resolve().parents[2] / "stdlib/std/fields.lsyn"
    p = subprocess.run([cli, "prove", fields, "alphabet"], capture_output=True, text=True, cwd=work, timeout=20)
    assert p.returncode == 0 and p.stdout.startswith("PROVED:"), p
    body = fields.read_text().split("function alphabet() -> Bytes:\n", 1)[1].split("\n\n", 1)[0]
    alphabet = """from std import iter

function alphabet() -> Bytes:
    ensures result.byte_length() == 96
    ensures result[95] == 9
    ensures iter.all(range(32 as UInt[8], 127), i => result[i - 32] == i)
""" + body + "\n"
    check(alphabet, "alphabet", "PROVED")
    check(alphabet.replace("[95]", "[94]"), "alphabet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(alphabet.replace("[95]", "[96]"), "alphabet", "E_COUNTEREXAMPLE", "E_INDEX")

    window = """from std import iter

function window(data: Bytes, begin: UInt[64], end: UInt[64]) -> Bytes:
    requires begin <= end and end <= data.byte_length()
    ensures result.byte_length() == end - begin
    ensures iter.all(range(result.byte_length()), i => result[i] == data[begin + i])
    return data[begin:end]
"""
    check(window, "window", "PROVED")
    check(window.replace("begin:end", "begin:end][::-1").replace("begin + i]", "end - 1 - i]"), "window", "PROVED")
    check(window.replace("begin:end", "begin:end][::-1"), "window", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(window.replace("begin <= end and ", ""), "window", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(window.replace("end <= data.byte_length()", "begin <= data.byte_length()"), "window", "E_COUNTEREXAMPLE", "E_INDEX")
    # Both orders are valid. A forward slice is empty when begin > end.
    either = window.replace("begin <= end and", "begin <= data.byte_length() and").replace("== end - begin", "<= data.byte_length()")
    check(either, "window", "PROVED")
    check(either.replace("begin + i]", "i]"), "window", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    payload = """from std import iter

function window(data: Bytes, first: UInt[64], size: UInt[64]) -> Bytes:
    requires first <= data.byte_length() and size <= data.byte_length() - first
    ensures result.byte_length() == size
    ensures iter.all(range(result.byte_length()), i => result[i] == data[first + i])
    return data[first:first + size]
"""
    # Edge HTTP/2 CONTINUATION payload after the frame size checks.
    check(payload, "window", "PROVED")
    check(payload.replace("first:first + size", "first:][:size"), "window", "PROVED")
    check(payload.replace("first:first + size", "first:first + size][::-1][::-1"), "window", "PROVED")
    check(payload.replace("first + size]", "first + size + 1]"), "window", "E_COUNTEREXAMPLE", "E_INDEX")

    for typ, n in [("UInt[1]", 1), ("Int[12]", 2), ("UInt[24]", 3),
                   ("Int[64]", 8), ("UInt[128]", 16), ("Int[504]", 63)]:
        for tag, other in [("be", "le"), ("le", "be")]:
            encoded = f"""function encode(x: {typ}) -> Bytes:
    ensures result.byte_length() == {n}
    ensures result.read_{tag}::[{typ}]().is_some()
    ensures result.read_{tag}::[{typ}]().value_or(0) == x
    ensures result == x.to_{other}_bytes()[::-1]
    return x.to_{tag}_bytes()
"""
            check(encoded, "encode", "PROVED")
            if n > 1:
                check(encoded.replace(f"return x.to_{tag}", f"return x.to_{other}"),
                      "encode", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
            restore = f"""function restore(data: Bytes) -> Bytes:
    requires data.byte_length() == {n}
    requires data.read_{tag}::[{typ}]().is_some()
    ensures result == data
    val x = data.read_{tag}::[{typ}]().value_or(0)
    return x.to_{tag}_bytes()
"""
            check(restore, "restore", "PROVED")

    packet_parts = """function packet(size: UInt[24], body: Bytes) -> Bytes:
    requires body.byte_length() <= 65535
    ensures result.byte_length() == body.byte_length() + 4
    ensures result.read_be_at::[UInt[24]](1).value_or(0) == size
    val raw = size.to_be_bytes()
    return b"X" + raw[:1] + raw[1:] + body
"""
    check(packet_parts, "packet", "PROVED")
    for parts in ('raw[:1] + raw[2:] + raw[1:2]', 'raw[:2] + b"X"', 'raw[::-1]'):
        check(packet_parts.replace("raw[:1] + raw[1:]", parts), "packet",
              "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(packet_parts.replace("raw[:1] + raw[1:]", "raw[::-1]").replace("read_be_at", "read_le_at"),
          "packet", "PROVED")
    # Small probes leave both middle bytes zero. A distinct byte
    # pattern must expose the permutation even when both ends agree.
    check("""function swapped(x: UInt[32]) -> Bytes:
    ensures result.read_be::[UInt[32]]().value_or(0) == x
    val raw = x.to_be_bytes()
    return raw[:1] + raw[2:3] + raw[1:2] + raw[3:]
""", "swapped", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    mixed = packet_parts.replace("body: Bytes", "other: UInt[24], body: Bytes")
    check(mixed.replace("raw[1:]", "other.to_be_bytes()[1:]"), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function raw(n: UInt[24]) -> Bytes:
    val tag: UInt[8] = 88
    return tag.to_be_bytes() + n.to_be_bytes()

function packet(size: UInt[24], body: Bytes) -> Bytes:
    requires body.byte_length() <= 65535
    ensures result.byte_length() == body.byte_length() + 4
    ensures result.read_be_at::[UInt[24]](1).value_or(0) == size
    return raw(size) + body
""", "packet", "PROVED")
    check(r"""function packet() -> Bytes:
    ensures result == b"\xff\xfe"
    val n: Int[12] = -2
    return n.to_be_bytes()
""", "packet", "PROVED")
    restored = """function packet(data: Bytes, offset: UInt[64]) -> Bytes:
    requires offset <= data.byte_length()
    requires data.byte_length() - offset >= 3
    requires data.read_be_at::[UInt[20]](offset).is_some()
    ensures result == data[offset:offset + 3]
    val n = data.read_be_at::[UInt[20]](offset).value_or(0)
    return n.to_be_bytes()
"""
    check(restored, "packet", "PROVED")
    check(restored.replace("to_be", "to_le").replace("offset + 3]", "offset + 3][::-1]"), "packet", "PROVED")
    # Invalid padding returns None. Re-encoding the fallback must not
    # restore the original bytes using a successful sibling path.
    check(restored.replace("    requires data.read_be_at::[UInt[20]](offset).is_some()\n", ""),
          "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # More than 16 bits rules out exhaustive replay. Check disjoint
    # groups, both operand orders, overlapping OR and XOR cancellation.
    for width, mask in [(32, 0x00ff00ff), (64, 0x0000ffff0000ffff)]:
        other = (1 << width) - 1 - mask
        head = f"function split(x: UInt[{width}]) -> UInt[{width}]:\n"
        for expression in [f"(x & {mask}) + ({other} & x)",
                           f"({mask} | x) - ({mask} - (x & {mask}))",
                           f"{mask} ^ (x ^ {mask})"]:
            check(head + f"    ensures result == x\n    return {expression}\n",
                  "split", "PROVED", "integer MIR contracts")
        swapped = head + f"""    ensures result == ((x | {mask}) - (x & {mask}))
    return {mask} ^ x
"""
        check(swapped, "split", "PROVED", "integer MIR contracts")
        check(swapped.replace(" ^ x", " | x"), "split", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
        check(head + f"    ensures result == x\n    return (x ^ {mask}) ^ {mask - 1}\n",
              "split", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # OR is not addition when the fields can share a set bit.
    check("""function packet(x: UInt[7], y: UInt[7]) -> UInt[8]:
    ensures result == (x as UInt[8]) + (y as UInt[8])
    return (x as UInt[8]) | (y as UInt[8])
""", "packet", "E_COUNTEREXAMPLE", "(1, 1): E_POSTCONDITION")
    # Edge HTTP/2 field layout, including the reserved bit in the stream word.
    packed = """function header(size: UInt[24], kind: UInt[8], flags: UInt[8], reserved: UInt[1], stream: UInt[31]) -> Bytes:
    ensures result.byte_length() == 9
    ensures result.read_be_at::[UInt[24]](0).value_or(0) == size
    ensures result[3] == kind
    ensures result[4] == flags
    ensures (result.read_be_at::[UInt[32]](5).value_or(0) >> 31) == (reserved as UInt[32])
    ensures (result.read_be_at::[UInt[32]](5).value_or(0) & 2147483647) == (stream as UInt[32])
    val word = ((reserved as UInt[32]) << 31) | (stream as UInt[32])
    return size.to_be_bytes() + kind.to_be_bytes() + flags.to_be_bytes() + word.to_be_bytes()
"""
    check(packed, "header", "PROVED")
    check(packed.replace("<< 31", "<< 30"), "header", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(packed.replace("read_be_at::[UInt[24]](0)", "read_be::[UInt[24]]()"),
          "header", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function packet(data: Bytes) -> UInt[32]:
    requires data.byte_length() == 4
    ensures result == data.read_be::[UInt[32]]().value_or(0)
    val x = data.read_be::[UInt[32]]().value_or(0)
    val tag = x >> 31
    val size = x & 2147483647
    return (tag << 31) | size
""", "packet", "PROVED")
    check("""function packet(tag: UInt[7], id: UInt[9]) -> Bytes:
    ensures result.byte_length() == 2
    ensures (result[0] >> 1) == (tag as UInt[8])
    ensures ((((result[0] & 1) as UInt[16]) << 8) | (result[1] as UInt[16])) == (id as UInt[16])
    val head = ((id >> 8) & 1).try_as::[UInt[8]]().ok().value_or(0)
    val tail = (id & 255).try_as::[UInt[8]]().ok().value_or(0)
    val first = ((tag as UInt[8]) << 1) | head
    return first.to_be_bytes() + tail.to_be_bytes()
""", "packet", "PROVED")
    check("""function packet(data: Bytes) -> UInt[8]:
    requires data.byte_length() > 0
    ensures result <= 7
    return (data[0] >> 2) & 7
""", "packet", "PROVED")
    rejected = """function rejected(x: UInt[64]) -> Bool:
    requires x > 255
    ensures result
    match x.try_as::[UInt[8]]():
        case Err(reason):
            return reason == ConversionError.OutOfRange
        case Ok(_):
            return false
"""
    check(rejected, "rejected", "PROVED")
    check(rejected.replace("OutOfRange", "ConstraintViolation"), "rejected",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    narrow = """function packet(x: Int[64]) -> UInt[8]:
    val n = x.try_as::[UInt[8]]().ok().value_or(17)
    if x < 0:
        assert n == 17
    elif x > 255:
        assert n == 17
    else:
        assert (n as Int[64]) == x
    return n
"""
    check(narrow, "packet", "PROVED")
    check(narrow.replace("== 17", "== 16"), "packet", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(narrow.replace("> 255", "> 256"), "packet", "E_COUNTEREXAMPLE", "E_ASSERT")
    shift = """function packet(x: UInt[8]) -> UInt[8]:
    ensures result >= 0
    return x << 1
"""
    check(shift, "packet", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(shift.replace("<< 1", ">> -1"), "packet", "E_COUNTEREXAMPLE", "E_SHIFT")
    check(shift.replace("<< 1", ">> 8").replace(">= 0", "== 0"), "packet", "PROVED")

    # Exercise generated code, including fields crossing several byte boundaries.
    for a, b in [(1, 7), (7, 9), (24, 8), (1, 31), (1, 63), (35, 29), (63, 1)]:
        n = (a + b) // 8
        derived = f"""@derive(BinaryHeader)
struct Header:
    a: UInt[{a}]
    b: UInt[{b}]

function packet(a: UInt[{a}], b: UInt[{b}]) -> Bytes:
    ensures read_Header(result) == Some((Header(a, b), {n}))
    return encode_Header(Header(a, b)).value_or(b"")
"""
        check(derived.split("function packet")[0], "Header", "PROVED", "BinaryHeader Header")
        check(derived, "packet", "PROVED")
        check(derived.replace(f", {n}))", f", {n - 1}))"), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(derived.replace("encode_Header(Header(a, b))", "encode_Header(Header(a, 0))"),
          "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    joined = """function packet(a: UInt[8], b: UInt[8]) -> Bytes:
    ensures result.byte_length() == 3
    ensures result[0] == a
    ensures result[1] == 33
    ensures result[2] == b
    return b"!".join([a.to_be_bytes(), b.to_be_bytes()])
"""
    check(joined, "packet", "PROVED")
    check(joined.replace('b"!"', 'b"?"'), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function packet(x: UInt[8]) -> Bytes:
    ensures result.byte_length() == 0
    val items: List[Bytes] = []
    return b"!".join(items)
""", "packet", "PROVED")
    variants = """function packet(x: UInt[8]) -> Bytes:
    ensures result.byte_length() == 0
    val absent: Option[Bytes] = None
    val empty: Option[Bytes] = Some(b"")
    assert absent != empty
    return empty.value_or(b"!")
"""
    check(variants, "packet", "PROVED")
    check(variants.replace("absent != empty", "absent == empty"), "packet", "E_COUNTEREXAMPLE", "E_ASSERT")

    # No user-written proof root. Include a signature containing source
    # delimiters and exercise the local names of the synthetic function.
    fixed = r"""@derive(BinaryHeader)
@magic(b"\x00\"\n\\\xff")
struct field0:
    @little_endian
    x: UInt[16]
    y: Int[8]

function verify_header(n: UInt[8]) -> UInt[8]:
    ensures result == n
    return n
"""
    check(fixed, "field0", "PROVED", "field0 (8 bytes)")
    check(fixed, "verify_header", "PROVED")
    check(fixed.replace("@little_endian", "@uleb128"), "field0", "PROVED", "canonical ULEB128")
    check("struct Plain:\n    x: UInt[8]\n", "Plain", "E_FUNCTION")
    wide = "@derive(BinaryHeader)\nstruct Wide:\n" + "".join(
        f"    x{i}: Int[8]\n" for i in range(32))
    check(wide, "Wide", "PROVED", "arbitrary input bytes")
    check(wide + "    x32: Int[8]\n", "Wide", "E_PROOF_UNKNOWN", "at most 32")
    signed_bytes = """function sign(borrow data: Bytes) -> Bytes:
    requires data.byte_length() == 2
    val a = data.read_be_at::[Int[8]](0).value_or(0)
    val b = data.read_le_at::[Int[8]](1).value_or(0)
    assert (a as Int[16]) == (data[0] as Int[16]) - 256 * ((data[0] >> 7) as Int[16])
    assert (b as Int[16]) == (data[1] as Int[16]) - 256 * ((data[1] >> 7) as Int[16])
    return data
"""
    check(signed_bytes, "sign", "PROVED")
    check(signed_bytes.replace("256", "255"), "sign", "E_COUNTEREXAMPLE", "E_ASSERT")
    for width in (8, 16, 24, 64, 504):
        for order, high in (("be", 0), ("le", width // 8 - 1)):
            sign = f"""function check_sign(borrow raw: Bytes) -> Bytes:
    requires raw.byte_length() == {width // 8}
    val value = raw.read_{order}::[Int[{width}]]().value_or(0)
    assert (value < 0) == (raw[{high}] >= 128)
    return value.to_{order}_bytes()
"""
            check(sign, "check_sign", "PROVED")
            check(sign.replace(">= 128", ">= 127"), "check_sign", "E_COUNTEREXAMPLE", "E_ASSERT")
            check(sign.replace("== (raw", "!= (raw").replace(">= 128", "< 128"), "check_sign", "PROVED")
            if width > 8:
                wrong = sign.replace(f"raw[{high}]", f"raw[{width // 8 - 1 - high}]")
                check(wrong, "check_sign", "E_COUNTEREXAMPLE", "E_ASSERT")
    check("""@derive(BinaryHeader)
struct Test:
    first: Int[8]
    @length(UInt[8])
    body: Bytes
    @little_endian
    last: Int[24]
""", "Test", "PROVED", "arbitrary input bytes")
    nested = """@derive(BinaryHeader)
@magic(b"Z")
struct field0:
    @little_endian
    size: UInt[16]

@derive(BinaryHeader)
struct Wire:
    kind: UInt[8]
    header: field0
    @length(header.size)
    payload: Bytes
"""
    check(nested, "Wire", "PROVED", "4 bytes + payload")
    check(nested.split("    @length")[0], "Wire", "PROVED", "4 bytes)")
    direct = nested.replace("    header: field0\n", "").replace("header.size", "kind")
    check(direct, "Wire", "PROVED", "length mismatch")
    check(direct.replace("@length(kind)", "@length(kind + 1)"), "Wire", "E_PROOF_UNKNOWN")
    check(direct + "    tail: UInt[8]\n", "Wire", "PROVED")
    for width in (8, 16, 32, 64):
        prefix = f"""@derive(BinaryHeader)
struct Record:
    @little_endian
    @length(UInt[{width}])
    data: Bytes
"""
        if width == 64:
            check(prefix, "Record", "E_PROOF_UNKNOWN", "automatic length prefix")
            continue
        check(prefix, "Record", "PROVED", "length overflow")
        check(prefix + "    tag: UInt[3]\n    flags: UInt[5]\n", "Record", "PROVED")
        check(prefix + "    @length(UInt[8])\n    other: Bytes\n", "Record", "PROVED", "arbitrary input bytes")
    shared = direct + """    @length(kind)
    target: Bytes
"""
    check(shared, "Wire", "PROVED", "2 payloads")
    check(shared.replace("    target: Bytes", "    target: Bytes\n    marker: UInt[16]"),
          "Wire", "PROVED", "arbitrary input bytes")
    check(direct + "    marker: UInt[8]\n    @length(UInt[16])\n    other: Bytes\n",
          "Wire", "PROVED", "length overflow, length mismatch")
    check(direct + "    @length(kind + 1)\n    other: Bytes\n", "Wire", "E_PROOF_UNKNOWN")
    extended = """@derive(BinaryHeader)
struct Test:
    @extended(8, 126, UInt[8], UInt[16])
    size: UInt[16]
"""
    check(extended, "Test", "PROVED", "canonical extensions and arbitrary input bytes")
    check(extended.replace("size: UInt[16]", "size: UInt[12]"), "Test", "PROVED", "1, 2 or 3 bytes")
    check(extended.replace("UInt[16])", "UInt[16], offset)"), "Test", "E_PROOF_UNKNOWN", "canonical extension")
    check(extended.replace("size: UInt[16]", "size: UInt[8]"), "Test", "E_PROOF_UNKNOWN")
    offset = extended.replace("UInt[16])", "UInt[16], offset)").replace("size: UInt[16]", "size: UInt[32]")
    check(offset, "Test", "PROVED", "canonical extensions and arbitrary input bytes")
    extra = offset[offset.index("    @extended"):]
    check(offset + extra.replace("size:", "x:") + extra.replace("size:", "y:"),
          "Test", "E_PROOF_UNKNOWN", "canonical extension")
    conditional = """@derive(BinaryHeader)
struct Record:
    flags: UInt[8]
    @when(flags & 8, 8)
    id: Option[UInt[16]]
    tail: UInt[8]
"""
    for test in ("flags & 8, 8", "flags & 8, 0", "flags, 3", "flags, 0", "flags, 255"):
        check(conditional.replace("flags & 8, 8", test), "Record", "PROVED",
              "conditional presence and arbitrary input bytes")
    check(conditional + "    @when(flags, 1)\n    other: Option[UInt[8]]\n",
          "Record", "E_PROOF_UNKNOWN", "conditional integer, byte array or fixed record")
    check(conditional.replace("    @when", "    @length(flags)\n    data: Bytes\n    @when"),
          "Record", "E_PROOF_UNKNOWN", "conditional integer, byte array or fixed record")
    indexed = """function marker(data: Bytes, other: Bytes) -> UInt[64]:
    requires data.byte_length() >= 2
    requires other.byte_length() >= data.byte_length()
    requires (data[0] as UInt[64]) + 2 <= data.byte_length()
    ensures result == (data[1 + (data[0] as UInt[64])] as UInt[64])
    return data[(data[0] as UInt[64]) + 1] as UInt[64]
"""
    check(indexed, "marker", "PROVED")
    for wrong in ("other[1 +", "data[0 +"):
        check(indexed.replace("data[1 +", wrong), "marker", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    suffix = """@derive(BinaryHeader)
struct Record:
    @length(UInt[16])
    body: Bytes
    a: UInt[16]
    b: UInt[3]
    c: UInt[5]
"""
    check(suffix, "Record", "PROVED", "arbitrary input bytes")
    # The marker position depends on a quotient from a packed length field.
    for width in (1, 2, 3, 5, 7, 9, 13, 15, 17, 20, 23, 25, 31):
        check(f"""@derive(BinaryHeader)
struct Test:
    tag: UInt[{8-width%8}]
    size: UInt[{width}]
    @length(size)
    data: Bytes
    marker: UInt[16]
""", "Test", "PROVED", "arbitrary input bytes")
    # Shadowed names must resolve relative to the record declaring the size.
    block = """@derive(BinaryHeader)
struct Prefix:
    n: UInt[8]
    @little_endian
    total: UInt[16]
    @length(n * 3 - 3)
    extra: Bytes

@derive(BinaryHeader)
struct Block:
    n: UInt[8]
    meta: Prefix
    @length(meta.total - meta.n * 3)
    data: Bytes
"""
    check(block, "Block", "PROVED", "length underflow and arbitrary input bytes")
    check(block, "Prefix", "PROVED", "length underflow and arbitrary input bytes")
    scaled = block.replace("n * 3 - 3", "n * 3").replace("n: UInt[8]", "n: UInt[32]")
    check(scaled, "Prefix", "PROVED", "arbitrary input bytes")
    check(scaled.replace("n * 3", "n * 4294967298"), "Prefix", "E_PROOF_UNKNOWN")
    check(block.replace("meta.total - meta.n", "meta.total + meta.n"), "Block", "E_PROOF_UNKNOWN")
    adjusted = """@derive(BinaryHeader)
struct raw:
    @little_endian
    length: UInt[16]
    tag: UInt[8]
    @length(length - 1)
    data: Bytes
"""
    check(adjusted, "raw", "PROVED", "arbitrary input bytes")
    check(adjusted.replace("UInt[16]", "UInt[32]"), "raw", "PROVED")
    check(adjusted.replace("UInt[16]", "UInt[8]").replace("length - 1", "length - 255"),
          "raw", "E_PROOF_UNKNOWN")
    check(adjusted.replace("UInt[16]", "UInt[64]"), "raw", "E_PROOF_UNKNOWN")
    check(adjusted.replace("struct raw", '@magic(b"Z")\nstruct raw'), "raw", "PROVED", "arbitrary input bytes")
    view = """function verify(data: Bytes) -> Bytes:
    requires data.byte_length() >= 3
    requires data[0:2] == b"AB"
    ensures result[0:2] == b"AB"
    return data
"""
    check(view, "verify", "PROVED")
    check(view.replace(" == ", " != "), "verify", "PROVED")
    for wrong in ('result[1:3] == b"AB"', 'result[0:3:2] == b"AB"',
                  'result[0:2] == b"AC"', 'result[0:2] != b"AB"'):
        check(view.replace('result[0:2] == b"AB"', wrong), "verify", "E_PROOF_UNKNOWN")
    prefixed = """@derive(BinaryHeader)
struct Record:
    @little_endian
    @length(UInt[16])
    data: Bytes
    marker: UInt[8]

function packet(data: Bytes, marker: UInt[8]) -> Bytes:
    requires data.byte_length() <= 65535
    ensures result.byte_length() == data.byte_length() + 3
    ensures (result.read_le_at::[UInt[16]](0).value_or(0) as UInt[64]) == data.byte_length()
    ensures result[data.byte_length()+2] == marker
    return encode_Record(Record(data, marker)).value_or(b"")
"""
    check(prefixed, "packet", "PROVED")
    check(prefixed.replace("read_le", "read_be"), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(prefixed.replace("+2]", "+1]"), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(nested.replace("    kind: UInt[8]", "".join(
        f"    x{i}: UInt[8]\n" for i in range(31)).rstrip()), "Wire", "E_PROOF_UNKNOWN", "at most 32")
    literal = r"""function packet(x: UInt[8]) -> Bytes:
    ensures result[:2] == b"AB"
    return b"AB" + x.to_be_bytes()
"""
    check(literal, "packet", "PROVED")
    check(literal.replace('return b"AB"', 'return b"AC"'), "packet", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    wire_field = """function field(data: Bytes, offset: UInt[64]) -> UInt[64]:
    requires offset <= data.byte_length()
    requires data.byte_length() - offset >= 2
    ensures result == (data[offset] as UInt[64]) * 256 + (data[offset + 1] as UInt[64])
    val code = data.read_be_at::[UInt[16]](offset)
    return code.value_or(17) as UInt[64]
"""
    check(wire_field, "field", "PROVED")
    check(wire_field.replace("read_be_at", "read_le_at"), "field", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(wire_field.replace("read_be_at", "read_le_at").replace(
        "data[offset] as UInt[64]) * 256 + (data[offset + 1]",
        "data[offset + 1] as UInt[64]) * 256 + (data[offset]"), "field", "PROVED")
    read_option = """function field(data: Bytes, offset: UInt[64]) -> UInt[64]:
    ensures result <= 65535
    val code = data.read_be_at::[UInt[16]](offset)
    if code.is_some():
        assert offset < data.byte_length()
    return code.value_or(17) as UInt[64]
"""
    check(read_option, "field", "PROVED")
    check(read_option.replace("offset < data", "offset + 2 < data"), "field", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Exact-buffer reads reject trailing bytes, offset reads permit them.
    exact = """function field(data: Bytes) -> UInt[16]:
    requires data.byte_length() == 3
    ensures result == 17
    return data.read_be::[UInt[16]]().value_or(17)
"""
    check(exact, "field", "PROVED")
    check(exact.replace("read_be::", "read_be_at::").replace("]]()", "]](0)"),
          "field", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(exact.replace("== 3", "== 1"), "field", "PROVED")
    check(exact.replace("read_be::", "read_be_at::").replace("]]()", "]](18446744073709551615)"),
          "field", "PROVED")
    for typ, low, high in [("Int[8]", -128, 127), ("Int[12]", -2048, 2047),
                           ("UInt[12]", 0, 4095), ("Int[16]", -32768, 32767)]:
        check(f"""function field(data: Bytes, offset: UInt[64]) -> Int[64]:
    ensures result >= {low}
    ensures result <= {high}
    return data.read_le_at::[{typ}](offset).value_or(17) as Int[64]
""", "field", "PROVED")
    for typ, raw, expected in [("Int[12]", "f800", -2048), ("Int[12]", "07ff", 2047),
                               ("Int[12]", "0800", 17), ("Int[12]", "f7ff", 17),
                               ("UInt[12]", "0fff", 4095), ("UInt[12]", "1000", 17)]:
        for order in ("be", "le"):
            data = bytes.fromhex(raw)
            if order == "le":
                data = data[::-1]
            literal = "".join(f"\\x{byte:02x}" for byte in data)
            code = f"""function field() -> Int[64]:
    ensures result == {expected}
    return b"{literal}".read_{order}::[{typ}]().value_or(17) as Int[64]
"""
            check(code, "field", "PROVED")
            check(code.replace(f"== {expected}", f"== {expected+1}"), "field", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    prefixed = """from std import iter

function payload(data: Bytes, offset: UInt[64]) -> Bytes:
    requires offset < data.byte_length()
    requires (data[offset] as UInt[64]) <= data.byte_length() - offset - 1
    ensures result.byte_length() == (data[offset] as UInt[64])
    ensures iter.all(range(result.byte_length()), i => result[i] == data[offset + 1 + i])
    val size = data[offset] as UInt[64]
    val start = offset + 1
    return data[start:start + size]
"""
    check(prefixed, "payload", "PROVED")
    check(prefixed.replace("offset <", "offset <="), "payload", "E_COUNTEREXAMPLE", "E_INDEX")
    check(prefixed.replace("offset - 1", "offset"), "payload", "E_COUNTEREXAMPLE", r'(b"\x02a", 0): E_INDEX')
    check(prefixed.replace("data[start:", "data[offset:"), "payload", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    other = prefixed.replace("data: Bytes,", "data: Bytes, other: Bytes,").replace(
        "    requires offset <", "    requires offset < other.byte_length()\n    requires offset <")
    check(other.replace("val size = data", "val size = other"), "payload", "E_COUNTEREXAMPLE", "E_INDEX")
    adjacent = prefixed.replace("    requires (data", "    requires offset + 1 < data.byte_length()\n    requires (data")
    check(adjacent.replace("val size = data[offset]", "val size = data[offset + 1]"),
          "payload", "E_COUNTEREXAMPLE", "E_INDEX")

    # Read a length from a fixed-width field in either byte order.
    for width in range(1, 5):
        for little in (False, True):
            terms = [f"(data[offset + {i}] as UInt[64]) * {256 ** (i if little else width-1-i)}"
                     for i in range(width)]
            frame = f"""from std import iter

function size(data: Bytes, offset: UInt[64]) -> UInt[64]:
    requires offset <= data.byte_length()
    requires data.byte_length() - offset >= {width}
    return {" + ".join(terms)}

function payload(data: Bytes, offset: UInt[64]) -> Bytes:
    requires offset <= data.byte_length()
    requires data.byte_length() - offset >= {width}
    requires size(data, offset) <= data.byte_length() - offset - {width}
    ensures result.byte_length() == size(data, offset)
    ensures iter.all(range(result.byte_length()), i => result[i] == data[offset + {width} + i])
    val start = offset + {width}
    return data[start:start + size(data, offset)]
"""
            check(frame, "payload", "PROVED")
            check(frame.replace(f"offset - {width}", f"offset - {width-1}"),
                  "payload", "E_COUNTEREXAMPLE", "E_INDEX")
            check(frame.replace("offset)]", "offset)][::-1]"), "payload", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

            native_read = frame.replace(" + ".join(terms),
                                        f"data.read_{'le' if little else 'be'}_at::[UInt[{8*width}]](offset).value_or(0) as UInt[64]")
            check(native_read, "payload", "PROVED")
            check(native_read.replace(f"offset - {width}", f"offset - {width-1}"),
                  "payload", "E_COUNTEREXAMPLE", "E_INDEX")

    check("""function widen_cell(x: UInt[8]) -> UInt[64]:
    ensures result <= 255
    return x as UInt[64]
""", "widen_cell", "PROVED")
    signed_cell = """function widen_cell(x: Array[Int[8], 4]) -> Int[64]:
    ensures result >= -128
    ensures result <= 127
    return x[0] as Int[64]
"""
    check(signed_cell, "widen_cell", "PROVED")
    check(signed_cell.replace(">= -128", ">= 0"), "widen_cell", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function changed(x: Array[UInt[8], 4]) -> UInt[64]:
    ensures result == (x[0] as UInt[64])
    var copy = x
    copy[0] = 77
    return copy[0] as UInt[64]
""", "changed", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    backwards = """from std import iter

function window(data: Bytes) -> Bytes:
    ensures result.byte_length() == data.byte_length()
    ensures iter.all(range(result.byte_length()), i => result[i] == data[data.byte_length() - 1 - i])
    return data[::-1]
"""
    check(backwards, "window", "PROVED")
    for invalid in ("data.byte_length()::-1", ":-1:-1", "-1::-1"):
        check(backwards.replace("::-1", invalid), "window", "E_COUNTEREXAMPLE", "E_INDEX")
    check(backwards.replace("::-1", "::0"), "window", "E_COUNTEREXAMPLE", "E_SLICE")
    check(backwards.replace("::-1", "data.byte_length():data.byte_length()").replace("== data.byte_length()", "== 0"),
          "window", "PROVED")
    restored = backwards.replace("data.byte_length() - 1 - i]", "i]").replace("data[::-1]", '(b"x" + data)[1:]')
    check(restored, "window", "PROVED")
    odd = backwards.replace("::-1", "::-2").replace("== data.byte_length()", "== (data.byte_length() + 1) // 2")
    check(odd.replace("1 - i]", "1 - 2 * i]"), "window", "PROVED")

    every_second = """from std import iter

function window(data: Bytes) -> Bytes:
    ensures result.byte_length() == (data.byte_length() + 1) // 2
    ensures iter.all(range(result.byte_length()), i => result[i] == data[2 * i])
    return data[::2]
"""
    check(every_second, "window", "PROVED")
    check(every_second.replace("::2", "::3"), "window", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(every_second.replace("2 * i", "2 * i + 1"), "window", "E_COUNTEREXAMPLE", "E_INDEX")
    dynamic = every_second.replace("data: Bytes)", "data: Bytes, step: Int)").replace("::2", "::step")
    check(dynamic, "window", "E_COUNTEREXAMPLE", "E_SLICE")
    check(dynamic.replace("    ensures result", "    requires step == 2\n    ensures result"), "window", "PROVED")

    identity_slice = """function restore(data: Bytes) -> Bytes:
    ensures result == data
    return data[::-1][::-1]
"""
    check(identity_slice, "restore", "PROVED")
    check(identity_slice.replace("[::-1][::-1]", "[:]"), "restore", "PROVED")
    check(identity_slice.replace("[::-1][::-1]", "[::-1]"), "restore", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(identity_slice.replace("[::-1][::-1]", "[:0]"), "restore", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(identity_slice.replace("[::-1][::-1]", "[:0][:1]"), "restore", "E_COUNTEREXAMPLE", "E_INDEX")

    rejoin = r"""function rejoin(data: Bytes, cut: UInt[64]) -> Bytes:
    requires cut <= data.byte_length()
    ensures result == data
    return data[:cut] + data[cut:]
"""
    parts = "data[:cut] + data[cut:]"
    check(rejoin, "rejoin", "PROVED")
    check(rejoin.replace(parts, 'data[:cut] + b"" + data[cut:]'), "rejoin", "PROVED")
    check(rejoin.replace(parts, "data[cut:cut] + data"), "rejoin", "PROVED")
    for bad in ("data[cut:] + data[:cut]", "data[:cut] + data[:cut]", "data[:cut] + data[cut:][::-1]"):
        check(rejoin.replace(parts, bad), "rejoin", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    swapped = rejoin.replace("data: Bytes,", "data: Bytes, other: Bytes,")
    swapped = swapped.replace("    ensures", "    requires data.byte_length() == other.byte_length()\n    ensures")
    check(swapped.replace("+ data[cut:]", "+ other[cut:]"), "rejoin", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    cut = rejoin.replace("data: Bytes,", "data: Bytes, first: UInt[64],")
    cut = cut.replace("    ensures", "    requires first <= cut\n    ensures")
    for body in ("data[:first] + data[first:cut] + data[cut:]", "data[:first] + (data[first:cut] + data[cut:])"):
        check(cut.replace(parts, body), "rejoin", "PROVED")
    check(cut.replace(parts, "data[:first] + data[cut:]"), "rejoin", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(cut.replace(parts, "data[:cut] + data[first:]"), "rejoin", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(cut.replace("first <= cut", "first == cut").replace(parts, "data[:cut] + data[first:]"), "rejoin", "PROVED")
    reverse = rejoin.replace("    return", "    val back = data[::-1]\n    return")
    check(reverse.replace(parts, "(back[:cut] + back[cut:])[::-1]"), "rejoin", "PROVED")
    even = rejoin.replace("cut <= data.byte_length()", "cut <= data[::2].byte_length()")
    even = even.replace("== data", "== data[::2]").replace("    return", "    val even = data[::2]\n    return")
    check(even.replace(parts, "even[:cut] + even[cut:]"), "rejoin", "PROVED")
    check("""function rejoin(data: Array[UInt[8], 4], cut: UInt[64]) -> Bytes:
    requires cut <= 4
    ensures result == data.to_bytes()
    var copy = data
    val original = copy.to_bytes()
    copy[3] = 0
    return original[:cut] + copy.to_bytes()[cut:]
""", "rejoin", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    replace_part = """function replace(data: Bytes, offset: UInt[64], part: Bytes) -> Bytes:
    requires offset <= data.byte_length() and part.byte_length() <= data.byte_length() - offset
    ensures result.byte_length() == data.byte_length()
    ensures result[:offset] == data[:offset]
    ensures result[offset:offset + part.byte_length()] == part
    ensures result[offset + part.byte_length():] == data[offset + part.byte_length():]
    return data[:offset] + part + data[offset + part.byte_length():]
"""
    check(replace_part, "replace", "PROVED")
    check(replace_part.replace("+ part + data[offset + part.byte_length():]", "+ (part + data[offset + part.byte_length():])"),
          "replace", "PROVED")
    check(replace_part.replace(" + part + ", " + part[::-1] + "), "replace", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(replace_part.replace("+ data[offset + part.byte_length():]", "+ data[offset:]"),
          "replace", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # The HTTP/2 PING acknowledgement changes only the flags byte.
    ack = r"""function ack(request: Bytes) -> Bytes:
    requires request.byte_length() == 17
    ensures result.byte_length() == request.byte_length()
    ensures result[:4] == request[:4]
    ensures result[4] == 1
    ensures result[5:] == request[5:]
    return request[:4] + b"\x01" + request[5:]
"""
    check(ack, "ack", "PROVED")
    check(ack.replace("== 17", ">= 5"), "ack", "PROVED")
    check(ack.replace("return request[:4]", "return request[1:5]"), "ack", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(ack.replace("+ request[5:]", "+ request[4:16]"), "ack", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(ack.replace("[:4] ==", "[:5] ==").replace("== request[:4]", "== request[:5]"),
          "ack", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    flag = ack.replace("result[4] == 1", r'result[4:5] == b"\x01"')
    check(flag, "ack", "PROVED")
    check(flag.replace("x01", "xff", 1), "ack", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(flag.replace("x01", "xff", 1).replace("[4:5] ==", "[4:5] !="), "ack", "PROVED")
    check("""function head(data: Bytes) -> UInt[8]:
    requires data != b""
    ensures result == data[0]
    return data[0]
""", "head", "PROVED")

    framed = r"""function frame(data: Bytes) -> Bytes:
    requires data.byte_length() <= 65536
    ensures result.starts_with(b"GET ")
    ensures result.ends_with(b"\r\n")
    ensures result[4:4 + data.byte_length()] == data
    return b"GET " + data + b"\r\n"
"""
    check(framed, "frame", "PROVED")
    check(framed.replace("GET ", "GET!", 1), "frame", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(framed.replace(r"\r\n", r"\r!", 1), "frame", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(framed.replace("starts_with", "ends_with"), "frame", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(framed.replace("GET ", r"\x00\xff +"), "frame", "PROVED")
    check(framed.replace("GET ", "", 1).replace(r"\r\n", "", 1), "frame", "PROVED")
    check("""function frame(data: Bytes) -> Bytes:
    requires data.byte_length() < 3
    ensures not result.starts_with(b"GET")
    ensures not result.ends_with(b"GET")
    return data
""", "frame", "PROVED")
    check("""function frame(data: Bytes) -> Bytes:
    requires data.byte_length() <= 256
    ensures not result.ends_with(b"ABC")
    val magic = b"AB"
    val result = b"ABC" + data + b"!"
    assert result.starts_with(magic)
    return result
""", "frame", "PROVED")

    read_frame = r"""function frame(data: Bytes) -> Bytes:
    requires data.starts_with(b"GET ")
    requires data.ends_with(b"\r\n")
    ensures result.byte_length() == data.byte_length() - 6
    assert data[:4] == b"GET "
    assert data[data.byte_length() - 1] == 10
    return data[4:data.byte_length() - 2]
"""
    check(read_frame, "frame", "PROVED")
    check(read_frame.replace("== 10", "== 11"), "frame", "E_COUNTEREXAMPLE", "E_ASSERT")
    # The shortest input satisfying both tests is GET followed by one space.
    overlap = read_frame.replace(r"\r\n", "T ").replace("    assert data[data.byte_length() - 1] == 10\n", "")
    check(overlap, "frame", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(overlap.replace(" - 6", " - 4").replace("4:data.byte_length() - 2", "4:"), "frame", "PROVED")
    guarded_frame = r"""function frame(data: Bytes) -> Bytes:
    if not data.starts_with(b"GET "):
        return b""
    assert data[3] == 32
    return data[4:]
"""
    check(guarded_frame, "frame", "PROVED")
    check(guarded_frame.replace("== 32", "== 33"), "frame", "E_COUNTEREXAMPLE", 'b"GET "')
    check(guarded_frame.replace("if not", "if"), "frame", "E_COUNTEREXAMPLE", "E_INDEX")
    check(guarded_frame.replace('return b""', 'assert not data.starts_with(b"GET ")\n        return b""'), "frame", "PROVED")
    check(r"""function frame(data: Array[UInt[8], 4]) -> Bytes:
    requires data.to_bytes().starts_with(b"\x00")
    ensures result.starts_with(b"\x00")
    var out = data
    out[0] = 1
    return out.to_bytes()
""", "frame", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    for method, longer in (("starts_with", "AB"), ("ends_with", "BA")):
        narrower = f'''function frame(data: Bytes) -> Bytes:
    requires not data.{method}(b"A")
    ensures not result.{method}(b"{longer}")
    return data
'''
        check(narrower, "frame", "PROVED")
        incompatible = narrower.replace("not data.", "data.").replace(f'b"{longer}"', 'b"CD"')
        check(incompatible, "frame", "PROVED")
        check(incompatible.replace("    ensures not result.", "    requires data.").replace(
            "    return data", "    ensures result == data\n    return data"), "frame", "E_PROOF_UNKNOWN")

    markers = r"""function frame(data: Bytes, head: Bytes, tail: Bytes) -> Bytes:
    requires data.byte_length() <= 256
    requires head.byte_length() <= 32 and tail.byte_length() <= 32
    ensures result.starts_with(head)
    ensures result.ends_with(tail)
    return head + data + tail
"""
    check(markers, "frame", "PROVED")
    check(markers.replace("head + data + tail", "tail + data + head"), "frame", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    strip_marker = r"""function frame(data: Bytes, head: Bytes) -> Bytes:
    requires data.starts_with(head)
    ensures result.byte_length() == data.byte_length() - head.byte_length()
    assert data[:head.byte_length()] == head
    return data[head.byte_length():]
"""
    check(strip_marker, "frame", "PROVED")
    suffix = strip_marker.replace("starts_with", "ends_with").replace("[:head.byte_length()]", "[data.byte_length() - head.byte_length():]")
    check(suffix.replace("[head.byte_length():]", "[:data.byte_length() - head.byte_length()]"), "frame", "PROVED")
    compare = strip_marker.replace("assert data[:head.byte_length()] == head",
                                    "assert iter.all(range(head.byte_length()), i => data[i] == head[i])")
    check("from std import iter\n\n" + compare, "frame", "PROVED")

    http_separator = r"""function join(data: Bytes) -> Bytes:
    requires data.byte_length() <= 65536
    ensures result.contains(b"\r\n\r\n")
    return b"HTTP/1.1 200 OK\r\n" + b"\r\n" + data
"""
    check(http_separator, "join", "PROVED")
    check(http_separator.replace("ensures result.contains", "ensures not result.contains"),
          "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    across = r"""function join(left: Bytes, right: Bytes) -> Bytes:
    requires left.byte_length() <= 8192 and right.byte_length() <= 8192
    requires left.ends_with(b"\r\n")
    requires right.starts_with(b"\r\n")
    ensures result.contains(b"\r\n\r\n")
    return left + right
"""
    check(across, "join", "PROVED")
    check(across.replace("left + right", "right + left"), "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    absent = r"""function join(left: Bytes, right: Bytes) -> Bytes:
    requires left.byte_length() <= 8192 and right.byte_length() <= 8192
    requires not left.contains(b"\r\n")
    requires not right.contains(b"\r\n")
    requires not left.ends_with(b"\r")
    ensures not result.contains(b"\r\n")
    return left + right
"""
    check(absent, "join", "PROVED")
    check(absent.replace(r'left.ends_with(b"\r")', r'right.starts_with(b"\n")'), "join", "PROVED")
    unguarded = absent.replace('    requires not left.ends_with(b"\\r")\n', '')
    check(unguarded, "join", "E_COUNTEREXAMPLE", r'(b"\r", b"\n")')
    check(unguarded.replace(r"\r\n", "abc"), "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(unguarded.replace("left + right", 'left + b"!" + right'), "join", "PROVED")
    check(absent.replace("left.ends_with", "left.contains"), "join", "PROVED")
    insert_tag = r"""function join(data: Bytes, tag: Bytes) -> Bytes:
    requires data.byte_length() <= 8192 and tag.byte_length() <= 256
    ensures result.contains(tag)
    return data + tag + b"!"
"""
    check(insert_tag, "join", "PROVED")
    check(insert_tag.replace("data + tag +", "data +"), "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    contains_guard = r"""function join(data: Bytes) -> Bytes:
    requires data.contains(b"abc")
    ensures result.byte_length() >= 3
    return data
"""
    check(contains_guard, "join", "PROVED")
    for predicate in ('result.contains(b"abc")', 'result.contains(b"bc")', 'result.contains(b"")'):
        check(contains_guard.replace("result.byte_length() >= 3", predicate), "join", "PROVED")
    # Knowing a substring exists never supplies a concrete index.
    for predicate in ('result.starts_with(b"abc")', 'result.ends_with(b"abc")', 'result[0] == 97'):
        check(contains_guard.replace("result.byte_length() >= 3", predicate), "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    no_marker = """function join(data: Bytes) -> Bytes:
    requires data.byte_length() >= 1
    requires not data.contains(b"AB")
    ensures not result.contains(b"AB")
    return data[1:]
"""
    check(no_marker, "join", "PROVED")
    for marker, step in (("AxB", "::2"), ("BA", "::-1")):
        changed = no_marker.replace("data.byte_length() >= 1", f'data.starts_with(b"{marker}")')
        check(changed.replace("[1:]", f"[{step}]"), "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(r"""function binary() -> Bytes:
    ensures result.contains(b"\x00\xff")
    ensures not result.contains(b"\xff\x00")
    ensures not result.contains(b"\x00\xff\x01")
    return b"\x00" + b"\xff"
""", "binary", "PROVED")
    check("""function fixed() -> Bytes:
    ensures result.contains(b"ABA")
    ensures not result.contains(b"AA")
    var out: Array[UInt[8], 5] = Array(65,66,65,66,65)
    return out.to_bytes()
""", "fixed", "PROVED")

    # Different markers on the two inputs need a joint replay probe.
    check(r"""function join(a: Bytes, b: Bytes) -> Bytes:
    requires a.byte_length() == 2 and b.byte_length() == 2
    requires a.ends_with(b"\x00\xff") and b.starts_with(b"\xff\xff")
    ensures result.contains(b"\xff\x00")
    return a + b
""", "join", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # Overlapping delimiters can move the selected offset across the join.
    boundary = r"""function boundary(data: Bytes) -> UInt[64]:
    requires data.byte_length() <= 8192
    requires not data.contains(b"\r\n\r\n")
    requires not data.ends_with(b"\r\n")
    val line = data + b"\r\n\r\n"
    match line.find(b"\r\n\r\n"):
        case Some(end):
            assert end == data.byte_length()
            return end
        case None:
            assert false
            return 0
"""
    reverse = boundary.replace("ends_with", "starts_with").replace(
        r'data + b"\r\n\r\n"', r'b"\r\n\r\n" + data').replace("line.find", "line.rfind").replace(
        "end == data.byte_length()", "end == 0")
    for code in (boundary, reverse):
        check(code, "boundary", "PROVED")
        weaker = "".join(line for line in code.splitlines(True) if "_with(" not in line)
        check(weaker, "boundary", "E_COUNTEREXAMPLE", r'(b"\r\n")')

    # Two distinct crossing hits and no match inside either input.
    for method, expected in (("find", 0), ("rfind", 1)):
        check(f"""function crossing(data: Bytes) -> UInt[64]:
    requires data.byte_length() == 2
    requires data.starts_with(b"aa")
    val buf = data + b"aa"
    match buf.{method}(b"aaa"):
        case Some(i):
            assert i == {expected}
            return i
        case None:
            assert false
            return 0
""", "crossing", "PROVED")

    for query, pos in [('find(b"aba", 1)', 2), ('rfind(b"aba", 4)', 0),
                       ('rfind(b"aba", 1, 5)', 2), ('find(b"aba", 1, 4)', None),
                       ('find(b"", 2, 4)', 2), ('rfind(b"", 2, 4)', 4),
                       ('find(b"", 4, 3)', None), ('rfind(b"", 6)', None)]:
        check(f"""function window() -> UInt[64]:
    val buf = b"ababa"
    match buf.{query}:
        case Some(i):
            assert {f'i == {pos}' if pos is not None else 'false'}
            return i
        case None:
            assert {'true' if pos is None else 'false'}
            return 0
""", "window", "PROVED")

    dynamic = """function locate(data: Bytes, tag: Bytes) -> UInt[64]:
    requires data.ends_with(tag)
    match data.rfind(tag):
        case Some(i):
            assert i == data.byte_length() - tag.byte_length()
            return i
        case None:
            assert false
            return 0
"""
    check(dynamic, "locate", "PROVED")
    # Presence proves that None is impossible, without fixing the offset.
    present = dynamic.replace("ends_with", "contains").replace(
        "i == data.byte_length() - tag.byte_length()", "i <= data.byte_length()")
    check(present, "locate", "PROVED")
    check(present.replace("i <= data.byte_length()", "i == 0"),
          "locate", "E_COUNTEREXAMPLE", "E_ASSERT")

    symbolic = r"""function boundary(data: Bytes) -> UInt[64]:
    match data.find(b"\r\n"):
        case Some(i):
            assert i + 2 <= data.byte_length()
            assert not data[:i + 1].contains(b"\r\n")
            assert data[i] == 13
            assert data[i + 1] == 10
            assert data[i:i + 2] == b"\r\n"
            return i
        case None:
            assert not data.contains(b"\r\n")
            return data.byte_length()
"""
    check(symbolic, "boundary", "PROVED")
    for bad in ("i + 2 < data.byte_length()", "i == 0", "data[i] == 10",
                r'data.starts_with(b"\r\n")', r'data.ends_with(b"\r\n")',
                r'not data[:i + 2].contains(b"\r\n")'):
        check(symbolic.replace("i + 2 <= data.byte_length()", bad),
              "boundary", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(symbolic.replace("assert not data.contains", "assert data.contains"),
          "boundary", "E_COUNTEREXAMPLE", "E_ASSERT")

    window = """function locate(data: Bytes, lo: UInt[64], hi: UInt[64]) -> UInt[64]:
    requires lo <= hi and hi <= data.byte_length()
    match data.rfind(b"aba", lo, hi):
        case Some(i):
            assert lo <= i
            assert i + 3 <= hi
            assert data[i:i + 3] == b"aba"
            assert not data[i + 1:hi].contains(b"aba")
            return i
        case None:
            assert not data[lo:hi].contains(b"aba")
            return hi
"""
    check(window, "locate", "PROVED")
    check(window.replace("rfind", "find").replace("[i + 1:hi]", "[lo:i + 2]"),
          "locate", "PROVED")
    # The marker and exclusive stop must be chosen together to replay
    # a counterexample to this strict inequality.
    check("""function strict(data: Bytes, lo: UInt[64], hi: UInt[64]) -> UInt[64]:
    requires lo <= hi and hi <= data.byte_length()
    match data.find(b"ab", lo, hi):
        case Some(i):
            assert i + 2 < hi
            return i
        case None:
            return hi
""", "strict", "E_COUNTEREXAMPLE", '(b"ab", 0, 2)')
    check("""function outside(data: Bytes) -> UInt[64]:
    requires data.byte_length() >= 1
    match data.find(b"aba", 1):
        case Some(i):
            return i
        case None:
            assert not data.contains(b"aba")
            return 0
""", "outside", "E_COUNTEREXAMPLE", "E_ASSERT")
    needle = """function locate(data: Bytes, tag: Bytes) -> UInt[64]:
    match data.rfind(tag):
        case Some(i):
            assert i + tag.byte_length() <= data.byte_length()
            assert data[i:i + tag.byte_length()] == tag
            return i
        case None:
            assert not data.contains(tag)
            return data.byte_length()
"""
    for method in ("find", "rfind"):
        check(needle.replace("rfind", method).replace("assert not data.contains(tag)",
              "assert tag.byte_length() > 0\n            assert not data.contains(tag)"),
              "locate", "PROVED")

    check("""function two(data: Bytes) -> UInt[64]:
    match data.find(b":"):
        case None:
            return 0
        case Some(i):
            match data.find(b":", i + 1):
                case None:
                    assert not data[i + 1:].contains(b":")
                    return 1
                case Some(j):
                    assert i < j
                    assert data[i] == 58
                    assert data[j] == 58
                    return 2
""", "two", "PROVED")

    # Search facts belong to the current iteration and match arm only.
    scan = r"""function boundary(data: Bytes) -> UInt[64]:
    ensures result == data.byte_length()
    var checked = 0 as UInt[64]
    for start in range(data.byte_length()):
        match data.find(b"\r\n", start):
            case Some(i):
                assert start <= i
                assert i + 2 <= data.byte_length()
                assert data[i:i + 2] == b"\r\n"
                assert not data[start:i + 1].contains(b"\r\n")
            case None:
                assert not data[start:].contains(b"\r\n")
        checked = checked + 1
    return checked
"""
    check(scan, "boundary", "PROVED")
    for bad in ("i + 2 < data.byte_length()", "start == i", "i < start"):
        check(scan.replace("start <= i", bad), "boundary", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(scan.replace("assert not data[start:]", "assert not data"),
          "boundary", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(scan.replace("assert start <= i", "assert data[i + 2] == 0"),
          "boundary", "E_COUNTEREXAMPLE", "E_INDEX")
    prefixes = """function prefixes(data: Bytes, tag: Bytes) -> UInt[64]:
    ensures result == data.byte_length()
    var stop = 0 as UInt[64]
    while stop < data.byte_length():
        stop = stop + 1
        match data.rfind(tag, stop):
            case None:
                assert not data[:stop].contains(tag)
            case Some(i):
                assert i + tag.byte_length() <= stop
                assert data[i:i + tag.byte_length()] == tag
    return stop
"""
    check(prefixes, "prefixes", "PROVED")
    check(prefixes.replace("<= stop", "< stop"), "prefixes", "E_COUNTEREXAMPLE", "E_ASSERT")

    widths = r"""from std import iter

function widths(data: Bytes) -> Array[UInt[64], 4]:
    requires data.byte_length() == 32
    ensures iter.all(range(4), j => result[j] <= 8)
    var out: Array[UInt[64], 4] = array.fill(0)
    for j in range(0 as UInt[64], 4):
        val lo = j * 8
        val hi = lo + 8
        match data.find(b"\x00", lo, hi):
            case Some(i):
                assert lo <= i and i < hi
                out[j] = i - lo
            case None:
                out[j] = 8
    return out
"""
    check(widths, "widths", "PROVED")
    check(widths.replace("<= 8", "< 8"), "widths", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(widths.replace("i - lo", "i"), "widths", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(widths.replace("i - lo", "i - lo - 1"), "widths", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    reverse = widths.replace(".find(", ".rfind(").replace("i - lo", "hi - i")
    check(reverse.replace("<= 8", "<= 8 and result[j] >= 1"), "widths", "PROVED")
    check(reverse.replace("<= 8", ">= 2"), "widths", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # A common interval does not establish equality between fields.
    check(widths.replace("result[j] <= 8", "result[j] == result[0]"),
          "widths", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # The number of iterations depends on where each separator occurs.
    consume = r"""function consume(data: Bytes) -> UInt[64]:
    ensures result == data.byte_length()
    var start = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(i):
                assert start <= i
                start = i + 2
            case None:
                start = data.byte_length()
    return start
"""
    check(consume, "consume", "PROVED")
    check(consume.replace("i + 2", "i + 3"), "consume", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(consume.replace("i + 2", "i"), "consume", "E_PROOF_UNKNOWN")
    check(consume.replace("start = data.byte_length()", "continue"), "consume", "E_PROOF_UNKNOWN")
    check(consume.replace("i + 2", "i + 1").replace("assert start <= i",
          "assert start <= i and i + 2 <= data.byte_length()"), "consume", "PROVED")

    backwards = """function reverse(data: Bytes) -> UInt[64]:
    ensures result == 0
    var stop = data.byte_length()
    while stop > 0:
        match data.rfind(b"aba", stop):
            case Some(i):
                assert i + 3 <= stop
                stop = i
            case None:
                stop = 0
    return stop
"""
    check(backwards, "reverse", "PROVED")
    check(backwards.replace("stop = i", "stop = i + 3"), "reverse", "E_PROOF_UNKNOWN")
    check(backwards.replace("stop = i", "stop = i - 1"), "reverse", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    dynamic_scan = """function scan(data: Bytes, tag: Bytes) -> UInt[64]:
    requires tag.byte_length() > 0
    ensures result == data.byte_length()
    var start = 0 as UInt[64]
    while start != data.byte_length():
        match data.find(tag, start):
            case Some(i):
                start = i + tag.byte_length()
            case None:
                start = data.byte_length()
    return start
"""
    check(dynamic_scan, "scan", "PROVED")
    check(dynamic_scan.replace(" > 0", " >= 0"), "scan", "E_PROOF_UNKNOWN")
    # Require the invariant on every path, including a conditional continue.
    stuck = dynamic_scan.replace("start = i + tag.byte_length()",
        "if i == start:\n                    continue\n                start = i + tag.byte_length()")
    check(stuck, "scan", "E_PROOF_UNKNOWN")

    line_count = r"""function count_lines(data: Bytes, base: UInt[64]) -> UInt[64]:
    requires base <= data.byte_length()
    ensures result * 2 <= data.byte_length() - base
    var start = base
    var count = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(i):
                assert start <= i
                assert not data[start:i].contains(b"\r\n")
                start = i + 2
                count = count + 1
            case None:
                assert not data[start:].contains(b"\r\n")
                start = data.byte_length()
    return count
"""
    check(line_count, "count_lines", "PROVED")
    check(line_count.replace("count + 1", "count + 2"), "count_lines", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(line_count.replace("i + 2", "i + 1"), "count_lines", "E_PROOF_UNKNOWN")

    # Progress relative to the old limit does not fix a moving bound.
    check("""function moving(data: Bytes) -> UInt[64]:
    ensures result <= data.byte_length()
    var start = 0 as UInt[64]
    var limit = data.byte_length()
    while start < limit:
        match data.find(b":", start, limit):
            case Some(i):
                start = i + 1
                limit = limit + 1
            case None:
                start = limit
    return start
""", "moving", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # A break preserves its own path facts, not the negated loop guard.
    remainder = r"""function remainder(data: Bytes) -> Bytes:
    ensures result.byte_length() <= data.byte_length()
    ensures not result.contains(b"\r\n")
    var start = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(i):
                start = i + 2
            case None:
                break
    return data[start:]
"""
    for action in ("break", "return data[start:]"):
        code = remainder.replace("break", action)
        check(code, "remainder", "PROVED")
        check(code.replace("<= data.byte_length()", "== 0"),
              "remainder", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(remainder.replace("break", "start = data.byte_length() + 1\n                break"),
          "remainder", "E_COUNTEREXAMPLE", "E_INDEX")
    check(remainder.replace("break", "continue"), "remainder", "E_PROOF_UNKNOWN")
    check(remainder.replace("start = i + 2", "start = i"), "remainder", "E_PROOF_UNKNOWN")

    line_break = r"""function count_lines(data: Bytes) -> UInt[64]:
    ensures result * 2 <= data.byte_length()
    var start = 0 as UInt[64]
    var count = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(i):
                start = i + 2
                count = count + 1
            case None:
                break
    return count
"""
    check(line_break, "count_lines", "PROVED")
    check(line_break.replace("break", "count += 1\n                break"),
          "count_lines", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    mixed = """function first(data: Bytes) -> UInt[64]:
    ensures result <= data.byte_length()
    var start = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b":", start):
            case Some(i):
                if i > start:
                    start = i
                    break
                start = i + 1
            case None:
                return data.byte_length()
    return start
"""
    check(mixed, "first", "PROVED")
    check(mixed.replace("start = i\n", "start = data.byte_length() + 1\n"),
          "first", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(mixed.replace("return data.byte_length()", "return data.byte_length() + 1"),
          "first", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # The second induction must not inherit i == 3 as a fact about j.
    sequential = """function two(data: Bytes) -> UInt[64]:
    ensures result <= data.byte_length()
    var stop = 0 as UInt[64]
    for i in range(data.byte_length()):
        if i == 3:
            break
        stop = stop + 1
    var copied = 0 as UInt[64]
    for j in range(stop):
        assert j < data.byte_length()
        copied = copied + 1
    return copied
"""
    check(sequential, "two", "PROVED")
    check(sequential.replace("assert j < data.byte_length()",
          "if data.byte_length() > 3 and stop == 3:\n            assert j != 0"),
          "two", "E_COUNTEREXAMPLE", "E_ASSERT")
    cap = """function cap(n: Int) -> Int:
    requires n >= 0
    ensures result <= n
    var y = 0
    for i in range(n):
        if i == 3:
            break
        y += 1
    return y
"""
    check(cap, "cap", "PROVED", induction)
    check(cap.replace("result <= n", "result == n"), "cap", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    for step in (0, 1):
        check(cap.replace("i == 3", f"i == {step}"), "cap", "PROVED", induction)
    # The window and size checks mirror the header scan in Edge's
    # reference client. Both the return and the break are reachable.
    pending = r"""function pending(raw: Bytes) -> Bytes:
    ensures result.byte_length() <= 16384
    ensures not result.contains(b"\r\n\r\n")
    var pos: UInt[64] = 0
    while pos < raw.byte_length():
        match raw.find(b"\r\n\r\n", pos):
            case None:
                if raw.byte_length() - pos > 16384:
                    return b""
                break
            case Some(mark):
                val end = mark + 4
                if end - pos > 16384:
                    return b""
                pos = end
    return raw[pos:]
"""
    check(pending, "pending", "PROVED")
    check(pending.replace("16384", "8").replace("pos > 8", "pos > 9"),
          "pending", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # The first loop's write expressions refer to its own index.
    twice = """function twice(data: Bytes) -> UInt[64]:
    requires data.byte_length() <= 16
    ensures result <= data.byte_length()
    var marks: Array[UInt[64], 16] = array.fill(0)
    for i in range(data.byte_length()):
        marks[i] = i
    var stop = 0 as UInt[64]
    for j in range(data.byte_length()):
        assert marks[j] == j
        if j == 4:
            break
        stop = stop + 1
    return stop
"""
    check(twice, "twice", "PROVED")
    check(twice.replace("marks[i] = i", "marks[i] = i + 1"), "twice", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Two unchanged samples do not imply preservation later in the loop.
    check(twice.replace("if j == 4:", "if j == 2:\n            marks[3] = 9\n        if j == 4:"),
          "twice", "E_COUNTEREXAMPLE", "E_ASSERT")

    # Nested inductions must keep the outer guard and resume each exit
    # independently, including an inner break and an early return.
    rows = r"""function visit(data: Bytes) -> UInt[64]:
    ensures result == data.byte_length()
    var start = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(end):
                for i in range(start, end):
                    assert i < data.byte_length()
                start = end + 2
            case None:
                start = data.byte_length()
    return start
"""
    check(rows, "visit", "PROVED")
    check(rows.replace("i < data.byte_length()", "i > start"), "visit", "E_COUNTEREXAMPLE", "E_ASSERT")
    early_row = r"""function check_rows(data: Bytes) -> UInt[64]:
    ensures result <= data.byte_length()
    var start = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(end):
                for i in range(start, end):
                    if i == 0:
                        return i
                    assert i < end
                start = end + 2
            case None:
                break
    return start
"""
    check(early_row, "check_rows", "PROVED")
    check(early_row.replace("return i", "return data.byte_length() + 1"),
          "check_rows", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    records = r"""function count_records(data: Bytes) -> UInt[64]:
    ensures result * 3 <= data.byte_length()
    var start = 0 as UInt[64]
    var count = 0 as UInt[64]
    while start < data.byte_length():
        match data.find(b"\r\n", start):
            case Some(end):
                var pos = start
                while pos < end:
                    match data.find(b":", pos, end):
                        case Some(sep):
                            assert pos <= sep and sep < end
                            pos = sep + 1
                        case None:
                            break
                assert pos <= end
                if pos > start:
                    count += 1
                start = end + 2
            case None:
                break
    return count
"""
    check(records.replace("result * 3", "result * 4"), "count_records",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(records, "count_records", "PROVED")
    check(records.replace("sep + 1", "sep + 2"), "count_records", "E_COUNTEREXAMPLE", r'(b":\r\n")')
    check(records.replace("count += 1", "count += 2"), "count_records", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    for stalled in (records.replace("sep + 1", "sep"), records.replace("end + 2", "end"),
                    records.replace("break", "continue", 1)):
        check(stalled, "count_records", "E_PROOF_UNKNOWN")

    triangle = """function pair(n: Int) -> Int:
    requires n >= 0
    ensures result * 2 == n * (n - 1)
    var total = 0
    for i in range(n):
        for j in range(i):
            assert j < i
            total += 1
    return total
"""
    check(triangle, "pair", "PROVED", induction)
    check(triangle.replace("range(i)", "range(i + 1)"), "pair", "E_COUNTEREXAMPLE", "E_ASSERT")
    square = """function pair(data: Bytes) -> UInt[64]:
    requires data.byte_length() <= 65535
    ensures result == data.byte_length() * data.byte_length()
    var total = 0 as UInt[64]
    for i in range(data.byte_length()):
        for j in range(data.byte_length()):
            assert i < data.byte_length()
            assert j < data.byte_length()
            total += 1
    return total
"""
    check(square, "pair", "PROVED")
    check(square.replace("j < data.byte_length()", "j <= i"), "pair", "E_COUNTEREXAMPLE", "E_ASSERT")
    small = """function pair(data: Bytes) -> UInt[8]:
    requires data.byte_length() <= 3
    ensures result <= 255
    var total = 0 as UInt[8]
    for i in range(data.byte_length()):
        for j in range(data.byte_length()):
            assert i < data.byte_length()
            assert j < data.byte_length()
            total += 16
    return total
"""
    check(small, "pair", "PROVED")
    check(small.replace("<= 3", "<= 4"), "pair", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    grid = """from std import iter

function grid() -> Array[UInt[64], 12]:
    ensures iter.all(range(0 as UInt[64], 12), k => result[k] == k)
    var out: Array[UInt[64], 12] = array.fill(0)
    for row in range(0 as UInt[64], 3):
        for col in range(0 as UInt[64], 4):
            val k = row * 4 + col
            out[k] = k
    return out
"""
    check(grid, "grid", "PROVED")
    check(grid.replace("row * 4 + col", "(2 - row) * 4 + (3 - col)"), "grid", "PROVED")
    check(grid.replace("== k", "== k * k").replace("out[k] = k", "out[k] = k * k"), "grid", "PROVED")
    check(grid.replace("row * 4", "row * 3"), "grid", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(grid.replace(", 12]", ", 14]").replace("row * 4", "row * 5"), "grid",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(grid.replace(", 4):", ", 3):"), "grid", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(grid.replace(", 4):", ", 5):"), "grid", "E_COUNTEREXAMPLE", "E_INDEX")
    check("""from std import iter

function grid(n: UInt[64]) -> Array[UInt[64], 14]:
    requires n <= 3
    ensures result[0] == 99 and result[13] == 99
    ensures iter.all(range(0 as UInt[64], n * 4), k => result[1 + k] == k)
    ensures iter.all(range(n * 4, 12), k => result[1 + k] == 99)
    var out: Array[UInt[64], 14] = array.fill(99)
    for row in range(n):
        for col in range(0 as UInt[64], 4):
            val k = row * 4 + col
            out[k + 1] = k
    return out
""", "grid", "PROVED")
    variable_width = """from std import iter

function grid(cols: UInt[64]) -> Array[UInt[64], 12]:
    requires cols <= 4
    ensures iter.all(range(0 as UInt[64], 3 * cols), k => result[k] == k)
    ensures iter.all(range(3 * cols, 12), k => result[k] == 99)
    var out: Array[UInt[64], 12] = array.fill(99)
    for row in range(0 as UInt[64], 3):
        for col in range(cols):
            val k = row * cols + col
            out[k] = k
    return out
"""
    for row in ("row", "(2 - row)"):
        for col in ("col", "(cols - 1 - col)"):
            code = variable_width.replace("row * cols + col", f"{row} * cols + {col}")
            check(code, "grid", "PROVED")
    reverse = variable_width.replace("row * cols", "(2 - row) * cols")
    check(reverse.replace("2 - row", "1 - row"), "grid", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(reverse.replace("cols <= 4", "cols <= 5"), "grid", "E_COUNTEREXAMPLE", "E_INDEX")
    check(reverse.replace("out[k] = k", "out[k] = row * cols + col"), "grid",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    signed_product = """function cost(x: Int[64], y: Int[64]) -> Array[Int[64], 3]:
    requires x >= -2
    requires x <= 2
    requires y >= -3
    requires y <= 3
    var acc: Array[Int[64], 3] = array.fill(0)
    for i in range(0 as UInt[64], 3):
        assert x * y >= -6
        assert x * y <= 6
        acc[i] = x * y
    return acc
"""
    check(signed_product, "cost", "PROVED")
    check(signed_product.replace(">= -6", ">= -5"), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Positive at both endpoints, false at x=1. A repeated variable
    # makes the polynomial ineligible for a corner-only proof.
    check(signed_product.replace("x * y >= -6", "(x - 1) * (x - 1) >= 1"),
          "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    weights = """from std import iter

function weights(n: UInt[64]) -> Array[UInt[64], 10]:
    requires n <= 10
    ensures iter.all(range(0 as UInt[64], n), i => result[i] <= 20)
    var out: Array[UInt[64], 10] = array.fill(0)
    for i in range(n):
        out[i] = i * (n - 1 - i)
    return out
"""
    check(weights, "weights", "PROVED")
    check(weights.replace("<= 20", "<= 19"), "weights", "E_COUNTEREXAMPLE", "(10): E_POSTCONDITION")
    check(weights.replace("n - 1 - i", "n - 2 - i"), "weights", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    # Exact integer minima can occur on either side of the real vertex.
    for form, low, high in [
        ("2 * x * x + 3 * x", -1, 14),
        ("2 * x * x - 3 * x", -1, 14),
        ("(x - 1) * (x - 1) + (y + 2) * (y + 2)", 0, 34),
        ("y * x * x + 3 * x", -18, 18),
        ("(y + 3) * x * x + x", -2, 26),
    ]:
        code = signed_product.replace("x * y", form).replace(">= -6", f">= {low}").replace("<= 6", f"<= {high}")
        check(code, "cost", "PROVED")
        check(code.replace(f"{form} >= {low}", f"{form} >= {low+1}"), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
        check(code.replace(f"{form} <= {high}", f"{form} <= {high-1}"), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Do not discard a common factor of unknown sign.
    check(signed_product.replace("x * y >= -6", "x * (y + 3) >= 0"),
          "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    small_square = """function square(x: Int[8]) -> Array[Int[8], 1]:
    requires x >= -11
    requires x <= 11
    ensures result[0] >= 0
    var acc: Array[Int[8], 1] = array.fill(0)
    for i in range(0 as UInt[64], 1):
        acc[i] = x * x
    return acc
"""
    check(small_square, "square", "PROVED")
    check(small_square.replace("-11", "-12"), "square", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(small_square.replace("<= 11", "<= 12"), "square", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    four_axes = """function cost(x: Int[64], y: Int[64], z: Int[64], w: Int[64]) -> Array[Int[64], 3]:
    requires x >= -2
    requires x <= 2
    requires y >= -3
    requires y <= 3
    requires z >= -1
    requires z <= 1
    requires w >= -2
    requires w <= 2
    var acc: Array[Int[64], 3] = array.fill(0)
    for i in range(0 as UInt[64], 3):
        assert x * y * z * w >= -12
        assert x * y * z * w <= 12
        acc[i] = x * y * z * w
    return acc
"""
    check(four_axes, "cost", "PROVED")
    check(four_axes.replace(">= -12", ">= -11"), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")

    def bounded_cost(template, form, low, high):
        return (template[:template.index("        assert ")] +
                f"        assert {form} >= {low}\n        assert {form} <= {high}\n" +
                f"        acc[i] = {form}\n    return acc\n")

    for form, high in [("(x + y - 2) * (x + y - 2)", 49),
                       ("(x - y + 1) * (x - y + 1)", 36),
                       ("x * x + y * y - 2 * x * y", 25)]:
        check(bounded_cost(signed_product, form, 0, high), "cost", "PROVED")
        check(bounded_cost(signed_product, form, 1, high), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
        check(bounded_cost(signed_product, form, 0, high-1), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    ordered = signed_product.replace("    var acc", "    requires x <= y\n    var acc")
    shifted = "(x - y - 1) * (x - y - 1)"
    check(bounded_cost(ordered, shifted, 1, 36), "cost", "PROVED")
    check(bounded_cost(signed_product, shifted, 1, 36), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    planar = "(x - y) * (x - y) + (z - w) * (z - w)"
    check(bounded_cost(four_axes, planar, 0, 34), "cost", "PROVED")
    check(bounded_cost(four_axes, planar, 0, 33), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Reject mismatched coefficients, including a missing copy of x*x.
    for form in ("x * x + y * y - 3 * x * y", "x * x + y * y - 2 * x * y + x",
                 "x * x + 2 * y * y - 2 * x * y"):
        check(bounded_cost(signed_product, form, 0, 25), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    shared = "x * x + y * y + z * z - 2 * x * y - 2 * x * z"
    check(bounded_cost(four_axes, shared, 0, 50), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    # Pair sweeps cannot reach the single failing point (-1, 2, -2).
    interior = """function cost(x: Int[64], y: Int[64], z: Int[64]) -> Array[Int[64], 3]:
    requires x >= -2
    requires x <= 2
    requires y >= -2
    requires y <= 2
    requires z >= -2
    requires z <= 2
    var acc: Array[Int[64], 3] = array.fill(0)
    for i in range(0 as UInt[64], 3):
        assert (x + 1) * (x + 1) + (y - 2) * (y - 2) + (z + 2) * (z + 2) >= 1
        acc[i] = x
    return acc
"""
    check(interior, "cost", "E_COUNTEREXAMPLE", "(-1, 2, -2): E_ASSERT")
    # Three distances cannot all attain their maxima simultaneously.
    for form, high in [
        ("(x - y) * (x - y) + 3 * (x - z) * (x - z)", 64),
        ("(x - y) * (x - y) + (x - z) * (x - z) + (y - z) * (y - z)", 32),
        ("(x + y) * (x + y) + (x + z) * (x + z) + (y + z) * (y + z)", 48),
        ("(x - y + 1) * (x - y + 1) + 3 * (x - z - 1) * (x - z - 1)", 84),
    ]:
        check(bounded_cost(interior, form, 0, high), "cost", "PROVED")
        check(bounded_cost(interior, form, 1, high), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
        check(bounded_cost(interior, form, 0, high-1), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    # A positive diagonal or higher degree invalidates corner-only minima.
    for form in ("(x - y) * (x - y) + (x - z) * (x - z) + x * x",
                 "x * x * y * y - x * x - y * y + 4"):
        check(bounded_cost(interior, form, 1, 64), "cost", "E_COUNTEREXAMPLE", "E_ASSERT")
    narrow = """function cost(x: Int[8], y: Int[8]) -> Array[Int[8], 3]:
    requires x >= -5
    requires x <= 5
    requires y >= -6
    requires y <= 6
    var acc: Array[Int[8], 3] = array.fill(0)
    for i in range(0 as UInt[64], 3):
        assert (x - y) * (x - y) >= 0
        assert (x - y) * (x - y) <= 127
        acc[i] = (x - y) * (x - y)
    return acc
"""
    for op in ("-", "+"):
        code = narrow.replace("x - y", f"x {op} y")
        check(code, "cost", "PROVED")
        check(code.replace("-5", "-6"), "cost", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    check("""from std import iter

function grid() -> Array[UInt[64], 24]:
    ensures iter.all(range(0 as UInt[64], 12), k => result[2 * k] == k and result[2 * k + 1] == k + 40)
    var out: Array[UInt[64], 24] = array.fill(0)
    for row in range(0 as UInt[64], 3):
        for col in range(0 as UInt[64], 4):
            val k = row * 4 + col
            out[2 * k] = k
            out[2 * k + 1] = k + 40
    return out
""", "grid", "PROVED")
    check("""from std import iter

function grid(data: Array[UInt[64], 12]) -> Array[UInt[64], 12]:
    ensures iter.all(range(0 as UInt[64], 3), r => iter.all(range(0 as UInt[64], 4), c => result[r * 4 + c] == data[r * 4 + (3 - c)]))
    var out: Array[UInt[64], 12] = array.fill(0)
    for row in range(0 as UInt[64], 3):
        for col in range(0 as UInt[64], 4):
            out[row * 4 + col] = data[row * 4 + (3 - col)]
    return out
""", "grid", "PROVED")
    check("""from std import iter

function grid(data: Array[UInt[64], 12]) -> Array[UInt[64], 12]:
    ensures iter.all(range(0 as UInt[64], 12), k => result[k] == data[k])
    var src = data
    var out: Array[UInt[64], 12] = array.fill(0)
    for row in range(0 as UInt[64], 3):
        for col in range(0 as UInt[64], 4):
            val k = row * 4 + col
            out[k] = src[k]
        src[8] = 77
    return out
""", "grid", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""from std import iter

function grid() -> Array[UInt[64], 12]:
    ensures iter.all(range(0 as UInt[64], 3), r => iter.all(range(0 as UInt[64], 4), c => result[r * 4 + c] == r * 10 + c))
    var out: Array[UInt[64], 12] = array.fill(0)
    for row in range(0 as UInt[64], 3):
        for col in range(0 as UInt[64], 4):
            out[(2 - row) * 4 + (3 - col)] = (2 - row) * 10 + (3 - col)
    return out
""", "grid", "PROVED")

    paired_block = """function copy_block(source: Array[UInt[8], 8], target: Array[UInt[8], 12], src: UInt[64], dst: UInt[64], size: UInt[64], pos: UInt[64]) -> Array[UInt[8], 12]:
    requires src <= source.length()
    requires dst <= target.length()
    requires size <= 4
    requires 2 * size <= source.length() - src
    requires 2 * size <= target.length() - dst
    requires pos < 2 * size
    ensures result[dst + pos] == source[src + pos]
    var out = target
    for i in range(size):
        out[dst + 2 * i] = source[src + 2 * i]
        out[dst + 2 * i + 1] = source[src + 2 * i + 1]
    return out
"""
    check(paired_block, "copy_block", "PROVED", "and MIR contracts")
    interleave = """function interleave(left: Array[UInt[8], 4], right: Array[UInt[8], 4], pos: Int) -> Array[UInt[8], 8]:
    requires 0 <= pos and pos < 4
    ensures result[2 * pos] == left[pos]
    ensures result[2 * pos + 1] == right[pos]
    var out: Array[UInt[8], 8] = Array(0, 0, 0, 0, 0, 0, 0, 0)
    for i in range(4):
        out[2 * i] = left[i]
        out[2 * i + 1] = right[i]
    return out
"""
    check(interleave, "interleave", "PROVED", "and MIR contracts")
    even, odd = pairs.splitlines(keepends=True)[4:6]
    check(pairs.replace(even + odd, odd + even), "copy_pairs", "PROVED")
    check(pairs.replace("2 * i", "6 - 2 * i"), "copy_pairs", "PROVED")
    check(pairs.replace(even, "        out[2 * i] = 0\n" + even), "copy_pairs", "PROVED")
    # Earlier writes still have to be safe and observations remain ordered.
    check(pairs.replace(even, "        out[2 * i] = source[8]\n" + even),
          "copy_pairs", "E_COUNTEREXAMPLE", "E_INDEX")
    check(pairs.replace(even, "        out[2 * i] = 0\n        assert out[2 * i] == 1\n" + even),
          "copy_pairs", "E_COUNTEREXAMPLE", "E_ASSERT")
    for wrong in (pairs.replace(even, even + "        out[2 * i] = 0\n"),
                  pairs.replace("source[2 * i + 1]", "source[2 * i]"),
                  pairs.replace("out[2 * i + 1]", "out[2 * i]"),
                  pairs.replace("2 * i", "i"),
                  pairs.replace("range(4)", "range(2)").replace("2 * i", "3 * i")):
        check(wrong, "copy_pairs", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(paired_block.replace("pos < 2 * size", "pos >= dst + 2 * size and pos < 12")
          .replace("result[dst + pos] == source[src + pos]", "result[pos] == target[pos]"),
          "copy_block", "PROVED")
    check(interleave.replace("2 * i", "6 - 2 * i").replace("[i]", "[3 - i]"),
          "interleave", "PROVED")
    check(interleave.replace("right[i]", "left[i]"), "interleave", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(interleave.replace("right[i]", "right[3 - i]"), "interleave", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    triple = interleave.replace(", 8]", ", 12]").replace("Array(0,", "Array(0, 0, 0, 0, 0,")
    triple = triple.replace("2 *", "3 *").replace("    return out", "        out[3 * i + 2] = left[3 - i]\n    return out")
    triple = triple.replace("    var out", "    ensures result[3 * pos + 2] == left[3 - pos]\n    var out")
    check(triple, "interleave", "PROVED")
    check(triple.replace("left[3 - i]", "left[i]"), "interleave", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    shift = """function shift(data: Array[UInt[8], 9], pos: Int) -> Array[UInt[8], 9]:
    requires 0 <= pos and pos < 8
    ensures result[pos + 1] == data[pos]
    var out = data
    for i in range(4):
        out[8 - 2 * i] = out[7 - 2 * i]
        out[7 - 2 * i] = out[6 - 2 * i]
    return out
"""
    check(shift, "shift", "PROVED", "and MIR contracts")
    move = """function move(data: Array[UInt[8], 32], src: Int, dst: Int, size: Int, pos: Int) -> Array[UInt[8], 32]:
    requires 0 <= src and src + size <= 32
    requires 0 <= dst and dst + size <= 32
    requires 0 <= pos and pos < size
    ensures result[dst + pos] == data[src + pos]
    var out = data
    if dst <= src:
        for i in range(size):
            out[dst + i] = out[src + i]
    else:
        for i in range(size):
            out[dst + size - 1 - i] = out[src + size - 1 - i]
    return out
"""
    check(move, "move", "PROVED", "and MIR contracts")
    all_positions = """function move(data: Array[UInt[8], 32], src: UInt[64], dst: UInt[64], size: UInt[64], pos: UInt[64]) -> Array[UInt[8], 32]:
    requires src <= 32
    requires size <= 32 - src
    requires dst <= 32
    requires size <= 32 - dst
    requires pos < 32
    ensures pos < dst or pos >= dst + size or result[pos] == data[src + pos - dst]
    ensures (dst <= pos and pos < dst + size) or result[pos] == data[pos]
    var out = data
    if dst <= src:
        for i in range(size):
            out[dst + i] = out[src + i]
    else:
        for i in range(size):
            out[dst + size - 1 - i] = out[src + size - 1 - i]
    return out
"""
    check(all_positions, "move", "PROVED", "and MIR contracts")
    # When moving right by one, both the order of the blocks and the
    # order within each block matter. All indices remain in bounds.
    high, low = shift.splitlines(keepends=True)[5:7]
    check(shift.replace(high + low, low + high), "shift", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(shift.replace("8 - 2 * i", "2 * i + 2").replace("7 - 2 * i", "2 * i + 1")
          .replace("6 - 2 * i", "2 * i"), "shift", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    for condition in ("dst >= src", "dst <= 32", "src > 32"):
        check(move.replace("dst <= src", condition), "move", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(move.replace("dst <= src", "dst >= src").replace("32", "1024"), "move", "E_PROOF_UNKNOWN")
    check(move.replace("range(size)", "range(size + 1)"), "move", "E_COUNTEREXAMPLE", "E_INDEX")
    # Disjoint ranges allow the opposite traversal order.
    disjoint = move.replace("    ensures", "    requires dst + size <= src or src + size <= dst\n    ensures")
    check(disjoint.replace("dst <= src", "dst >= src"), "move", "PROVED")
    check(all_positions.replace("dst <= src", "dst >= src"), "move", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(all_positions.replace("    return out", "    out[0] = 0\n    return out"),
          "move", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(all_positions.replace("    if dst", "    out[0] = 0\n    if dst"),
          "move", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(all_positions.replace("    return out", "    assert size <= 1\n    return out"),
          "move", "E_COUNTEREXAMPLE", "E_ASSERT")

    periodic = """function repeat_block(data: Array[UInt[8], 12], pos: Int) -> Array[UInt[8], 12]:
    requires 0 <= pos and pos < 12
    ensures result[pos] == data[pos % 3]
    var out = data
    for i in range(9):
        out[3 + i] = out[i]
    return out
"""
    check(periodic, "repeat_block", "PROVED", "and MIR contracts")
    offset_repeat = """function repeat_block(data: Array[UInt[8], 12], start: Int, size: Int, pos: Int) -> Array[UInt[8], 12]:
    requires 0 <= start and 0 <= size
    requires start + size + 3 <= 12
    requires start <= pos and pos < start + size + 3
    ensures result[pos] == data[start + (pos - start) % 3]
    var out = data
    for i in range(size):
        out[start + 3 + i] = out[start + i]
    return out
"""
    check(offset_repeat, "repeat_block", "PROVED", "and MIR contracts")
    seeded = """function fill(value: UInt[8], pos: Int) -> Array[UInt[8], 8]:
    requires 0 <= pos and pos < 8
    ensures result[pos] == value
    var out: Array[UInt[8], 8] = Array(0, 0, 0, 0, 0, 0, 0, 0)
    out[0] = value
    for i in range(7):
        out[i + 1] = out[i]
    return out
"""
    check(seeded, "fill", "PROVED", "and MIR contracts")
    tile = """function tile(pattern: Array[UInt[8], 3], pos: Int) -> Array[UInt[8], 12]:
    requires 0 <= pos and pos < 12
    ensures result[pos] == pattern[pos % 3]
    var out: Array[UInt[8], 12] = Array(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    for i in range(12):
        out[i] = pattern[i % 3]
    return out
"""
    check(tile, "tile", "PROVED", "and MIR contracts")
    backwards = periodic.replace("pos % 3", "9 + (pos - 9) % 3").replace(
        "out[3 + i] = out[i]", "out[8 - i] = out[11 - i]")
    check(backwards, "repeat_block", "PROVED")
    check(backwards.replace("out[11 - i]", "data[9 + (8 - i - 9) % 3]"), "repeat_block", "PROVED")
    check(periodic.replace("out[i]", "data[(i + 3) % 3]"), "repeat_block", "PROVED")
    check(periodic.replace("12", "65536").replace("range(9)", "range(65533)"),
          "repeat_block", "PROVED")
    check(periodic.replace("pos: Int", "pos: UInt[64]"), "repeat_block", "PROVED")
    check(periodic.replace("pos % 3", "pos % 0"), "repeat_block", "E_COUNTEREXAMPLE", "E_DIVIDE_ZERO")
    for wrong in (periodic.replace("pos % 3", "pos % 4"),
                  periodic.replace("out[i]", "out[i + 1]"),
                  periodic.replace("out[i]", "data[(i + 1) % 3]"),
                  periodic.replace("out[i]", "data[i]"),
                  periodic.replace("    for i", "    out[0] = 0\n    for i"),
                  backwards.replace("out[11 - i]", "out[10 - i]")):
        check(wrong, "repeat_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(seeded.replace("out[0] = value", "out[0] = 0"), "fill", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(tile.replace("pos % 3", "(pos - 6) % 3"), "tile", "PROVED")
    check(tile.replace("i % 3", "(i + 1) % 3"), "tile", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(tile.replace("i % 3", "i % 4"), "tile", "E_COUNTEREXAMPLE", "E_INDEX")
    # Adjacent positions of another array cannot be treated as part of the seed.
    partial = tile.replace("range(12)", "range(9)").replace("out[i]", "out[3 + i]")
    check(partial, "tile", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(partial.replace("0 <= pos", "3 <= pos"), "tile", "PROVED")
    # Equal ranges alone do not make two different modular indices equal.
    check(tile.replace("pattern[pos % 3]", "pattern[(pos + 1) % 3]"), "tile",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    dynamic = """function repeat_block(data: Array[UInt[8], 12], period: Int, pos: Int) -> Array[UInt[8], 12]:
    requires 0 < period and period <= 12
    requires 0 <= pos and pos < 12
    ensures result[pos] == data[pos % period]
    var out = data
    for i in range(12 - period):
        out[period + i] = out[i]
    return out
"""
    check(dynamic, "repeat_block", "PROVED", "and MIR contracts")
    dynamic_offset = """function repeat_block(data: Array[UInt[8], 12], start: Int, period: Int, pos: Int) -> Array[UInt[8], 12]:
    requires 0 <= start and 0 < period
    requires start + period <= 12
    requires start <= pos and pos < 12
    ensures result[pos] == data[start + (pos - start) % period]
    var out = data
    for i in range(12 - start - period):
        out[start + period + i] = out[start + i]
    return out
"""
    check(dynamic_offset, "repeat_block", "PROVED", "and MIR contracts")
    check(dynamic.replace("12", "65536"), "repeat_block", "PROVED")
    check(dynamic.replace(": Int", ": UInt[64]"), "repeat_block", "PROVED")
    check(dynamic.replace("out[i]", "data[(period + i) % period]"), "repeat_block", "PROVED")
    reverse_dynamic = dynamic.replace("pos % period", "12 - period + (pos - (12 - period)) % period")
    reverse_dynamic = reverse_dynamic.replace("out[period + i] = out[i]", "out[11 - period - i] = out[11 - i]")
    check(reverse_dynamic, "repeat_block", "PROVED")
    shifted = dynamic.replace("period: Int", "rounds: Int, period: Int")
    shifted = shifted.replace("pos % period", "(pos + rounds * period) % period")
    check(shifted, "repeat_block", "PROVED")
    check(shifted.replace("rounds * period", "rounds * period + 1"),
          "repeat_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # Only integer multiples of the period can be removed.
    half_period = shifted.replace("period: Int", "half: Int").replace("period", "(2 * half)")
    check(half_period, "repeat_block", "PROVED")
    check(half_period.replace("rounds * (2 * half)", "rounds * half"),
          "repeat_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(dynamic.replace("0 < period", "0 <= period"), "repeat_block", "E_COUNTEREXAMPLE", "E_DIVIDE_ZERO")
    check(dynamic.replace("12 - period", "13 - period"), "repeat_block", "E_COUNTEREXAMPLE", "E_INDEX")
    for wrong in ("data[i]", "data[(i + 1) % period]", "data[i % (i + 1)]"):
        check(dynamic.replace("out[i]", wrong), "repeat_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(dynamic.replace("pos % period", "pos % (period + 1)"),
          "repeat_block", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function residue(data: Array[UInt[8], 8], period: Int) -> UInt[8]:
    requires 0 < period and period <= 8
    ensures result == data[1]
    return data[1 % period]
""", "residue", "E_COUNTEREXAMPLE", "E_POSTCONDITION")

    # Universal predicates bind a fresh index without changing the user function signature.
    every = """from std import iter

function repeat_prefix(data: Array[UInt[8], 12], period: UInt[64]) -> Array[UInt[8], 12]:
    requires 0 < period and period <= data.length()
    ensures iter.all(range(data.length()), i => result[i] == data[i % period])
    var out = data
    for i in range(data.length() - period):
        out[period + i] = out[i]
    return out
"""
    check(every, "repeat_prefix", "PROVED")
    every_move = """from std import iter

function move(data: Array[UInt[8], 32], src: UInt[64], dst: UInt[64], size: UInt[64]) -> Array[UInt[8], 32]:
    requires src <= 32
    requires size <= 32 - src
    requires dst <= 32
    requires size <= 32 - dst
    ensures iter.all(range(data.length()), pos => pos < dst or pos >= dst + size or result[pos] == data[src + pos - dst])
    ensures iter.all(range(data.length()), pos => (dst <= pos and pos < dst + size) or result[pos] == data[pos])
    var out = data
    if dst <= src:
        for i in range(size):
            out[dst + i] = out[src + i]
    else:
        for i in range(size):
            out[dst + size - 1 - i] = out[src + size - 1 - i]
    return out
"""
    check(every_move, "move", "PROVED")
    all_numbers = """from std import iter

function test(n: Int) -> Int:
    requires n >= 0
    ensures iter.all(range(n), i => 0 <= i and i < result)
    return n
"""
    check(all_numbers, "test", "PROVED")
    reference = """from std import iter

function nonnegative(i: Int) -> Bool:
    requires i >= 0
    return i >= 0

function test(n: Int) -> Int:
    requires n >= 0
    ensures iter.all(range(n), nonnegative)
    return n
"""
    check(reference, "test", "PROVED")
    check(every.replace("12", "65536"), "repeat_prefix", "PROVED")
    check(every.replace("12", "65536").replace("out[i]", "data[i]"), "repeat_prefix", "E_PROOF_UNKNOWN")
    check(every.replace("out[i]", "data[i]"), "repeat_prefix", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(every.replace("    return out", "    out[11] = 0\n    return out"),
          "repeat_prefix", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(every.replace("range(data.length())", "range(data.length() + 1)"),
          "repeat_prefix", "E_COUNTEREXAMPLE", "E_INDEX")
    # At period == 12 the range is empty. Its local assumptions cannot
    # exclude that input from a later obligation.
    scoped = every.replace("range(data.length())", "range(period, 12)")
    check(scoped.replace("    var out", "    ensures period < 12\n    var out"),
          "repeat_prefix", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(every_move.replace("if dst <= src", "if dst >= src"), "move", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(every_move.replace("    return out", "    out[0] = 0\n    return out"),
          "move", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(all_numbers.replace("range(n)", "range(n, 0, -1)").replace("0 <= i and i < result",
          "0 < i and i <= result"), "test", "PROVED")
    check(all_numbers.replace("range(n)", "range(n, 0)").replace("0 <= i and i < result", "false"),
          "test", "PROVED")
    # A range visits a progression. Bounds alone do not prove membership.
    even = all_numbers.replace("range(n)", "range(0, n, 2)")
    check(even, "test", "PROVED")
    check(even.replace("0 <= i and i < result", "i % 2 == 0"), "test", "PROVED")
    check(even.replace("0 <= i and i < result", "i != 3"), "test", "PROVED")
    check(even.replace("0 <= i and i < result", "iter.any(range(0, n, 2), j => j == i)"), "test", "PROVED")
    check(even.replace("0 <= i and i < result", "i != 4").replace("n >= 0", "n >= 9"),
          "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(even.replace("0, n, 2", "0, n, 0"), "test", "E_COUNTEREXAMPLE", "range step must not be zero")
    check(even.replace("0, n, 2", "0, n, n").replace("n >= 0", "n > 0"), "test", "E_PROOF_UNKNOWN")
    check(even.replace("0, n, 2", "n, 0, 3").replace("0 <= i and i < result", "false"), "test", "PROVED")
    check(even.replace("0, n, 2", "0, n, -3").replace("0 <= i and i < result", "false"), "test", "PROVED")
    # Resolve exact steps and offsets only from the enclosing path.
    edge = """from std import iter

function test(a: UInt[8], b: UInt[8], step: Int) -> UInt[8]:
    requires a == 250 and b == 255
    requires step == 2
    ensures iter.any(range(a, b, step), i => i == 254)
    return a
"""
    check(edge, "test", "PROVED")
    check(edge.replace("step == 2", "step >= 2"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(edge.replace("i == 254", "i == 253"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(edge.replace("step == 2", "step == 0"), "test", "E_COUNTEREXAMPLE", "range step must not be zero")
    fixed_width = edge.replace("a == 250 and b == 255", "b >= a and b - a == 5").replace("i == 254", "i == b - 1")
    check(fixed_width, "test", "PROVED")
    lane = even.replace("0, n, 2", "1, n, 3").replace("0 <= i and i < result", "i % 3 == 1")
    check(lane, "test", "PROVED")
    fixed = even.replace("Int", "UInt[8]").replace("0, n, 2", "0, n, 1000000000000000000000")
    check(fixed.replace("0 <= i and i < result", "i == 0"), "test", "PROVED")
    down = even.replace("0, n, 2", "n, 0, -3").replace("n >= 0", "n >= 9").replace("Int", "UInt[8]")
    down = down.replace("iter.all", "iter.any").replace("0 <= i and i < result", "i == n - 6")
    check(down, "test", "PROVED")
    check(down.replace("n - 6", "n - 5"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(down.replace("iter.any", "not iter.any").replace("n - 6", "n - 5"), "test", "PROVED")
    check(down.replace("iter.any", "not iter.all").replace("i ==", "i !="), "test", "PROVED")
    check(down.replace("n - 6", "0"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(down.replace("n >= 9", "n == 9").replace("n - 6", "n - 10"), "test", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(all_numbers.replace("i < result", "i < result - 1"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    nested = all_numbers.replace("0 <= i and i < result", "iter.all(range(n), j => j < n and i < result)")
    check(nested, "test", "PROVED")
    check(nested.replace("j < n and i < result", "j == i"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(reference.replace("requires i >= 0", "requires i > 0"), "test", "E_COUNTEREXAMPLE", "E_PRECONDITION")

    none_match = every.replace("ensures iter.all", "ensures not iter.any").replace("result[i] ==", "result[i] !=")
    check(none_match, "repeat_prefix", "PROVED")
    check(none_match.replace("12", "65536"), "repeat_prefix", "PROVED")
    check(none_match.replace("12", "65536").replace("out[i]", "data[i]"), "repeat_prefix", "E_PROOF_UNKNOWN")
    check(none_match.replace("    return out", "    out[11] = 0\n    return out"),
          "repeat_prefix", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(none_match.replace("range(data.length())", "range(data.length() + 1)"),
          "repeat_prefix", "E_COUNTEREXAMPLE", "E_INDEX")
    absent = all_numbers.replace("iter.all", "not iter.any").replace("0 <= i and i < result", "i < 0 or i >= result")
    check(absent, "test", "PROVED")
    check(absent.replace("range(n)", "range(n, 0, -1)").replace("i < 0 or i >= result", "i <= 0 or i > result"),
          "test", "PROVED")
    check(absent.replace("    return n", "    ensures n > 0\n    return n"),
          "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(absent.replace("range(n)", "range(n, 0)").replace("i < 0 or i >= result", "true"), "test", "PROVED")
    check(absent.replace("i >= result", "i == 0"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(absent.replace("not iter.any", "iter.any"), "test", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(absent.replace("not iter.any", "iter.any").replace("n >= 0", "n > 0").replace("i >= result", "i == 0"),
          "test", "PROVED")
    check(nested.replace("iter.all(range(n), j => j < n and i < result)",
                         "not iter.any(range(n), j => j >= n or i >= result)"), "test", "PROVED")
    negative = reference.replace("iter.all", "not iter.any").replace("return i >= 0", "return i < 0")
    check(negative, "test", "PROVED")
    check(negative.replace("requires i >= 0", "requires i > 0"), "test", "E_COUNTEREXAMPLE", "E_PRECONDITION")

    # A witness proves a short-circuit result only after every earlier
    # evaluation has been shown safe. Nothing beyond it is required.
    witness = """from std import iter

function locate(n: Int, pos: Int) -> Int:
    requires 0 <= pos and pos < n
    ensures iter.any(range(n), i => i == result)
    return pos
"""
    check(witness, "locate", "PROVED")
    check(witness.replace("iter.any", "not iter.all").replace("i == result", "i != result"), "locate", "PROVED")
    check(witness.replace("range(n)", "range(n, 0, -1)").replace("i == result", "i == 1"), "locate", "PROVED")
    check(witness.replace("i == result", "i == n - 1"), "locate", "PROVED")
    check(witness.replace("pos < n", "pos <= n"), "locate", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(witness.replace("range(n)", "range(n, n)"), "locate", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(witness.replace("range(n)", "range(0, n, 2)"), "locate", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(witness.replace("i == result", "i == result and i < 0"), "locate", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(witness.replace("i == result", "i == result or i == 0"), "locate", "PROVED")
    check(witness.replace("    return pos", "    ensures pos == 0\n    return pos"),
          "locate", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(all_numbers.replace("0 <= i and i < result", "iter.any(range(n), j => j == i)"), "test", "PROVED")
    # The index is inferred from a comparison. Neither a fractional
    # crossing nor facts from a failing predicate path establish a match.
    affine = witness.replace("0 <= pos and pos < n", "n >= 4").replace("i == result", "i == n - 2")
    for condition in ("i == n - 2", "n - i == 2", "2 * i == 2 * n - 4", "i + 2 == n",
                      "2 * i > 2 * n - 5 and i < n - 1", "2 * i < 2 * n - 3 and i > n - 3",
                      "i > n - 3 and i < n - 1", "i == n - 2 or i == n"):
        check(affine.replace("i == n - 2", condition), "locate", "PROVED")
    check(affine.replace("iter.any", "not iter.all").replace("i ==", "i !="), "locate", "PROVED")
    check(affine.replace("range(n)", "range(n, 0, -1)"), "locate", "PROVED")
    check(affine.replace("iter.any(range(n), i => i == n - 2)",
                         "iter.all(range(n), i => iter.any(range(n), j => j == n - i - 1))"), "locate", "PROVED")
    for condition in ("2 * i == 2 * n - 3", "i == n - 2 and i < 0", "i == n + 2", "i == n - 5"):
        check(affine.replace("i == n - 2", condition), "locate", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    # At n=255 the forward search stops at 253. In reverse it fails
    # before the match. The mathematical hint never excuses an overflow.
    checked = affine.replace("Int", "UInt[8]").replace("i == n - 2", "i + 2 == n")
    check(checked, "locate", "PROVED")
    check(checked.replace("range(n)", "range(n, 0, -1)"), "locate", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(checked.replace("i + 2 == n", "i + 2 == n + 1"), "locate", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(checked.replace("i + 2 == n", "i - 2 == n - 4"), "locate", "E_COUNTEREXAMPLE", "E_OVERFLOW")

    limited = """from std import iter

function at_four(i: Int) -> Bool:
    requires i <= 4
    return i == 4

function test(n: Int) -> Int:
    requires n >= 5
    ensures iter.any(range(n), at_four)
    return n
"""
    stepped = limited.replace("range(n)", "range(0, n, 2)")
    check(stepped.replace("i <= 4", "i != 3"), "test", "PROVED")
    check(stepped.replace("i <= 4", "i != 2"), "test", "E_COUNTEREXAMPLE", "E_PRECONDITION")
    check(limited, "test", "PROVED")
    for condition in ("i > 0", "i < 4", "i != 2"):
        check(limited.replace("i <= 4", condition), "test", "E_COUNTEREXAMPLE", "E_PRECONDITION")
    place = """from std import iter

function place(data: Array[UInt[8], 12], pos: UInt[64], value: UInt[8]) -> Array[UInt[8], 12]:
    requires pos < data.length()
    ensures iter.any(range(data.length()), i => result[i] == value)
    var out = data
    out[pos] = value
    return out
"""
    check(place, "place", "PROVED")
    check(place.replace("12", "65536"), "place", "PROVED")
    check(place.replace("range(data.length())", "range(data.length() + 1)"), "place", "PROVED")
    check(place.replace("    return out", "    out[pos] = 0\n    return out"),
          "place", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(place.replace("requires pos <", "requires pos <="), "place", "E_COUNTEREXAMPLE", "E_INDEX")

    # Preconditions in the entry CFG must cover every feasible path.
    interval = """function repeat(low: Int, high: Int, x: Int) -> Int:
    requires low >= 0
    requires high >= low
    ensures result == (high - low) * x
    var total = 0
    for i in range(low, high):
        assert i >= 0
        total += x
    return total
"""
    separate = "low >= 0\n    requires high >= low"
    for requirement in ("low >= 0 and high >= low", separate,
                        "high >= low and low >= 0", "high >= low\n    requires low >= 0",
                        "low > -1 and high > low - 1",
                        "(low >= 0 and high >= low) or (low >= 2 and high > low)",
                        "(low < 0 and low >= 0) or (low >= 0 and high >= low)"):
        check(interval.replace(separate, requirement), "repeat", "PROVED", induction)
    check(interval.replace(separate, "low >= 0 or high >= low"),
          "repeat", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(interval.replace(separate, "high >= low"), "repeat", "E_COUNTEREXAMPLE", "E_ASSERT")
    check(interval.replace(separate, "low >= 0 and high >= low and high < low"),
          "repeat", "E_PROOF_UNKNOWN")
    check(interval.replace(separate, "low == high and high > low"),
          "repeat", "E_PROOF_UNKNOWN")
    transitive = """function repeat(low: Int, mid: Int, high: Int, x: Int) -> Int:
    requires low >= 0 and mid >= low and high >= mid
    ensures result == (high - low) * x
    var total = 0
    for i in range(low, high):
        assert i >= 0
        total += x
    return total
"""
    check(transitive, "repeat", "PROVED", induction)
    check(transitive.replace(" and ", "\n    requires "), "repeat", "PROVED", induction)
    check(transitive.replace("mid >= low", "mid >= low + 1").replace("high >= mid", "high > mid")
          .replace("assert i >= 0", "assert high >= low + 2"), "repeat", "PROVED", induction)
    check(transitive.replace("mid >= low", "mid >= low - 1"), "repeat", "E_COUNTEREXAMPLE")
    check(transitive.replace("high >= mid", "high >= mid and low > high"), "repeat", "E_PROOF_UNKNOWN")
    for guard in ("x != 0 and n >= 0", "n >= 0 and x != 0", "x != 0\n    requires n >= 0",
                  "n >= 0\n    requires x != 0", "x == 3 and n >= 0", "n >= 0 and x == 3", "x == 3\n    requires n >= 0",
                  "n >= 0\n    requires x == 3", "n >= 0 and x >= 1 and x <= 3"):
        check(unbounded.replace("0 <= n", guard), "repeat", "PROVED", induction)
    # Later preconditions cannot mask an earlier failing helper call.
    short = """function checked(x: Int) -> Int:
    requires x >= 0
    return x

function repeat(n: Int, x: Int) -> Int:
    requires n >= 0 and checked(n) >= 0
    ensures result == n * x
    var y = 0
    for i in range(n):
        y += x
    return y
"""
    check(short, "repeat", "PROVED", induction)
    check(short.replace(" and ", "\n    requires "), "repeat", "PROVED", induction)
    check(short.replace("n >= 0 and checked(n) >= 0", "checked(n) >= 0 and n >= 0"),
          "repeat", "E_COUNTEREXAMPLE", "(-1, 0): E_PRECONDITION")
    check(short.replace("n >= 0 and checked(n) >= 0", "n >= 0 or checked(n) >= 0"),
          "repeat", "E_COUNTEREXAMPLE", "(-1, 0): E_PRECONDITION")

    # Moving an induction step into another function preserves the proof.
    extracted = """function add_index(total: Int, i: Int, n: Int) -> Int:
    requires i >= 0
    requires i < n
    ensures result == total + i
    return total + i

function series(n: Int) -> Int:
    requires n >= 0
    ensures 2 * result == n * (n - 1)
    var total = 0
    for i in range(n):
        total = add_index(total, i, n)
    return total
"""
    check(extracted, "series", "PROVED", induction)
    combined = extracted.replace("i >= 0\n    requires i < n", "i >= 0 and i < n")
    check(combined, "series", "PROVED", induction)
    for condition in ("not (i >= n)", "n >= 1", "i != n", "not (i == n)", "i + 1 <= n"):
        check(extracted.replace("requires i < n", "requires " + condition), "series", "PROVED", induction)
    check(extracted.replace("i < n", "i + 1 < n"), "series", "E_COUNTEREXAMPLE", "(1): E_PRECONDITION")
    check(extracted.replace("i < n", "i != 1000000"), "series", "E_PROOF_UNKNOWN")
    check(extracted.replace("result == total + i", "result == total + i + 1"),
          "series", "E_COUNTEREXAMPLE", "(1): E_POSTCONDITION")
    check(extracted.replace("return total + i", "assert i < 2\n    return total + i"),
          "series", "E_COUNTEREXAMPLE", "(3): E_ASSERT")
    check(extracted.replace("return total + i", "return total + i + i * (i - 1)"),
          "series", "E_COUNTEREXAMPLE", "(3): E_POSTCONDITION")
    check(extracted.replace("    ensures result == total + i\n", "").replace("return total + i", "return total - i"),
          "series", "E_COUNTEREXAMPLE", "(2): E_POSTCONDITION")
    # Only the body may rely on the continuation condition. The last
    # header evaluation must also satisfy the callee's requirements.
    header_call = """function bound(n: Int, i: Int) -> Int:
    requires i >= 0
    ensures result == n
    return n

function count(n: Int) -> Int:
    requires n >= 0
    ensures result == n
    var i = 0
    while i < bound(n, i):
        i += 1
    return i
"""
    check(header_call, "count", "PROVED", induction)
    check(header_call.replace("requires i >= 0", "requires i < n"),
          "count", "E_COUNTEREXAMPLE", "(0): E_PRECONDITION")
    # The helper contract must not replace the root's domain or goal.
    identity = """function identity(x: Int) -> Int:
    requires x >= 0
    ensures result == x
    return x

"""
    check(identity + series.replace("range(n)", "range(identity(n))"), "series", "PROVED", induction)
    check(identity + series.replace("requires n >= 0", "requires identity(n) >= 0"),
          "series", "E_COUNTEREXAMPLE", "(-1): E_PRECONDITION")
    check(identity + series.replace("n * (n - 1)", "identity(n) * (n - 1)"), "series", "PROVED", induction)
    check(identity + series.replace("n * (n - 1)", "n * identity(n - 1)"),
          "series", "E_COUNTEREXAMPLE", "(0): E_PRECONDITION")
    nested_step = """function bounded(i: Int, stop: Int) -> Int:
    requires i >= 0
    ensures result == i
    if i >= stop:
        return -1
    return i

function append(total: Int, i: Int, n: Int) -> Int:
    requires i >= 0 and i < n
    ensures result == total + i
    return total + bounded(i, n)

function series(n: Int) -> Int:
    requires n >= 0
    ensures result == n * (n - 1)
    var total = 0
    for i in range(n):
        total = append(total, i, n)
        total = append(total, i, n)
    return total
"""
    check(nested_step, "series", "PROVED", induction)
    check(nested_step.replace("i >= stop", "i >= stop - 1"), "series", "E_COUNTEREXAMPLE", "(1): E_POSTCONDITION")
    check(nested_step.replace("i >= stop", "i == 1000000"), "series", "E_PROOF_UNKNOWN")
    check(nested_step.replace("append(total, i, n)", "append(total, i, n - 1)", 1),
          "series", "E_COUNTEREXAMPLE", "(1): E_PRECONDITION")
    check(extracted.replace("range(n)", "range(n, 0, -1)").replace("i >= 0", "i > 0")
          .replace("i < n", "i <= n").replace("n - 1", "n + 1"), "series", "PROVED", induction)

    # A sampled run can refute a contract, never establish it.
    check(series.replace("total += i", "total += i + i * (i - 1)"),
          "series", "E_COUNTEREXAMPLE", "(3): E_POSTCONDITION")
    check("""function quotient(x: Int) -> Int:
    requires x != 0
    ensures result == result
    return 100 // x
""", "quotient", "E_PROOF_UNKNOWN", "not affine")
    check("""function quotient(x: Int) -> Int:
    ensures result == result
    return 100 // (x - 37)
""", "quotient", "E_COUNTEREXAMPLE", "(37): E_DIVIDE_ZERO")
    check("""function narrow(x: Int[32]) -> Int[32]:
    ensures result == result
    return x * x
""", "narrow", "E_COUNTEREXAMPLE", "(2147483647): E_OVERFLOW")
    check("""function inner(x: Int) -> Int:
    requires x != 19
    return x * x

function outer(x: Int) -> Int:
    requires x > 0
    ensures result >= 0
    return inner(x)
""", "outer", "E_COUNTEREXAMPLE", "(19): E_PRECONDITION")
    check("""function pair(x: Int, y: Int) -> Int:
    requires x > 5
    requires y < -7
    ensures result != -48
    return x * y
""", "pair", "E_COUNTEREXAMPLE", "(6, -8): E_POSTCONDITION")
    check("""function conditional(x: Int, active: Bool) -> Int:
    requires active
    ensures result != 9
    return x * x
""", "conditional", "E_COUNTEREXAMPLE", "(3, true): E_POSTCONDITION")
    check("""function distant(n: Int) -> Int:
    requires n >= 0
    ensures result == n
    var y = 0
    for i in range(n):
        if i == 1000000:
            break
        y += 1
    return y
""", "distant", "E_PROOF_UNKNOWN", "range bounds")

    # Python supplies the expected weighted sum, independent of MIR cursors.
    weighted = """function scale(x: Int) -> Int:
    ensures result == 6 * x
    var y = 0
    for i in range(4):
        y += i * x
    return y
"""
    check(weighted, "scale", "PROVED")
    for args in [(0, 0, 1), (2, 1, 1), (3, 5, 9), (-5, 6, 3), (9, -3, -2), (-4, 5, -1)]:
        loop = weighted.replace("range(4)", f"range{args}")
        expected = sum(range(*args))
        for delta in (0, 1):
            check(loop.replace("6 * x", f"({expected + delta}) * x"), "scale",
                  "E_COUNTEREXAMPLE" if delta else "PROVED")
    check(weighted.replace("range(4)", "range(x)"), "scale", "E_COUNTEREXAMPLE", "(1): E_POSTCONDITION")
    check(weighted.replace("range(4)", "range(0, 4, x)"), "scale", "E_COUNTEREXAMPLE", "(0): E_ASSERT")
    check(weighted.replace("range(4)", "range(10000)"), "scale", "E_PROOF_UNKNOWN", "budget")
    check(weighted.replace("range(4)", "range(0, 4, 0)"), "scale", "E_COUNTEREXAMPLE", "E_ASSERT")
    guarded = """function guarded(x: Int) -> Int:
    requires x != 77
    ensures result == x
    if x == 77:
        for i in range(0, 3, 0):
            return i
    return x
"""
    check(guarded, "guarded", "PROVED")
    check(guarded.replace("x != 77", "x != 76"), "guarded", "E_COUNTEREXAMPLE", "(77): E_ASSERT")
    for args in ("250 as UInt[8], 255, 3", "5 as UInt[8], 0, -3"):
        check(f"""function edge(x: Int) -> Int:
    ensures result == 2 * x
    var y = 0
    for i in range({args}):
        y += x
    return y
""", "edge", "PROVED")
    check("""function count(x: Int) -> Int:
    var y = 0
    for i in range(3):
        for j in range(5):
            if j == 1:
                continue
            if j == 4:
                break
            y += x
    return y

function total(x: Int) -> Int:
    ensures result == 9 * x
    return count(x)
""", "total", "PROVED")
    check(weighted.replace("y += i * x", "y += i * x\n        assert y != 24690"),
          "scale", "E_COUNTEREXAMPLE", "E_ASSERT")

    # All inputs outside this interval fail requires. Python enumeration
    # supplies an independent oracle for roots of either sign and slope.
    for slope in (-7, -3, 0, 2, 5):
        for offset in (-11, 0, 13):
            for op in ("!=", ">=", "<"):
                def passes(x):
                    y = slope * x + offset
                    return {"!=": y != 0, ">=": y >= 0, "<": y < 0}[op]
                valid = all(passes(x) for x in range(-4, 8))
                check(f"""function line(x: Int) -> Int:
    requires x >= -4 and x <= 7
    ensures result {op} 0
    return ({slope}) * x + ({offset})
""", "line", "PROVED" if valid else "E_COUNTEREXAMPLE")
    # Check every signed 17-bit input independently, including intermediate
    # overflow even if the final mathematical result would fit.
    for factor, bias, limit in [(3, -27, 18000), (-4, 17, 20000), (-2, -2, 32767),
                                (2, 4, 32767), (5, 0, 13107), (5, 0, 13108)]:
        safe = True
        for x in range(-65536, 65536):
            if -limit <= x <= limit:
                product = x * factor
                safe &= -65536 <= product <= 65535 and -65536 <= product + bias <= 65535
        check(f"""function checked(x: Int[17]) -> Int[17]:
    requires x >= -{limit} and x <= {limit}
    ensures result == result
    return x * ({factor}) + ({bias})
""", "checked", "PROVED" if safe else "E_COUNTEREXAMPLE")

    wide_distance = distance.replace("UInt[8]", "UInt[64]")
    check(wide_distance, "distance", "PROVED", "paired affine")
    check(wide_distance.replace("return b - a", "return a - b"), "distance",
          "E_COUNTEREXAMPLE", "(0, 1): E_OVERFLOW")
    check(distance.replace("UInt[8]", "Int[64]"), "distance", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check("""function guarded(a: UInt[64], b: UInt[64]) -> UInt[64]:
    requires a <= 18446744073709551615 - b
    ensures result >= a and result >= b
    return a + b
""", "guarded", "PROVED")
    check("""function flags(use: Bool, x: Int, z: Int, y: Int) -> Int:
    requires z > 99
    ensures result >= 0
    if use:
        return x * 2 - y
    return 0
""", "flags", "E_COUNTEREXAMPLE", "(true,")
    check("""function triangle(a: Int, b: Int, c: Int) -> Int:
    ensures result >= 0
    return a + b + c
""", "triangle", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function mixed(a: Int, b: Int, c: Int) -> Int:
    requires a < b
    ensures result >= 0
    return b + c
""", "mixed", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function even(x: Int, y: Int) -> Int:
    ensures result != 1
    return 6 * x - 10 * y
""", "even", "PROVED")
    check(f"""function exact(x: Int, y: Int) -> Int:
    requires x > {10**33}
    ensures result != 1
    return 3 * x - 5 * y
""", "exact", "E_COUNTEREXAMPLE", f"({10**33+2}, {6*10**32+1})")
    # Two equalities intersect at exactly one lattice point far from zero.
    check(f"""function crossing(x: Int, y: Int) -> Int:
    requires 2 * x + 3 * y == {5*huge+3}
    ensures result != {huge-4}
    return 5 * x - 4 * y
""", "crossing", "E_COUNTEREXAMPLE", f"({huge}, {huge+1})")

    # Independent exhaustive oracle for bounded portions of the integer plane.
    for a, b in [(1, 1), (-2, 3), (3, -5), (-4, -3), (7, 2), (-1, 6)]:
        for c, d in [(1, -1), (-3, 2), (2, 4)]:
            for goal in (-13, 0, 7, 19):
                answers = [c*x + d*y for x in range(-8, 10) for y in range(-6, 8)
                           if -5 < a*x + b*y <= 3]
                code = f"""function plane(x: Int, y: Int) -> Int:
    requires x >= -8 and x <= 9 and y >= -6 and y <= 7
    requires ({a}) * x + ({b}) * y > -5
    requires ({a}) * x + ({b}) * y <= 3
    ensures result != ({goal})
    return ({c}) * x + ({d}) * y
"""
                check(code, "plane", "E_COUNTEREXAMPLE" if goal in answers else "PROVED")

    buffer = """function end_offset(offset: UInt[64], length: UInt[64], capacity: UInt[64]) -> UInt[64]:
    requires offset <= capacity
    requires length <= capacity - offset
    ensures result <= capacity
    ensures result >= offset
    return offset + length
"""
    check(buffer, "end_offset", "PROVED", "joint affine partitions")
    check(buffer.replace("capacity - offset", "capacity"), "end_offset",
          "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(buffer.replace("length <= capacity - offset", "length + offset <= capacity"),
          "end_offset", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check(buffer.replace("    requires offset <= capacity\n", ""),
          "end_offset", "E_COUNTEREXAMPLE", "E_OVERFLOW")
    check("""function ordered(low: Int, mid: Int, high: Int) -> Int:
    requires low < mid and mid < high
    ensures result >= 2
    return high - low
""", "ordered", "PROVED", "joint affine partitions")
    check("""function sum4(a: Int, b: Int, c: Int, d: Int) -> Int:
    requires a >= 0 and b >= 0 and c >= 0 and d >= 0
    ensures result >= 0
    return a + b + c + d
""", "sum4", "PROVED")
    check("""function skip(a: Int, b: Int, c: Int) -> Int:
    ensures result >= 0
    return 3*a + 5*b + 7*c
""", "skip", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check("""function skip(a: Int, b: Int, c: Int) -> Int:
    requires a >= 0
    requires b >= 0
    requires c >= 0
    ensures result >= 0
    return 3*a + 5*b + 7*c
""", "skip", "E_PROOF_UNKNOWN", "integral affine projection")
    check(f"""function exact3(a: Int, flag: Bool, b: Int, c: Int) -> Int:
    requires flag and a + b == {huge} and b + c == {huge+1} and c - a == 1
    ensures result != {huge+4}
    return a + b + c
""", "exact3", "E_COUNTEREXAMPLE", f"(3, true, {huge-3}, 4)")
    # Independent exhaustive enumeration of all allowed triples.
    for sign in (-1, 1):
        for pivot in (-3, 0, 4):
            for target in (-10, -5, -1, 0, 3, 6, 9):
                reachable = {a + sign*b - c for a in range(-3, 5) for b in range(-4, 4)
                             for c in range(-2, 4) if a + b >= pivot and b < c}
                code = f"""function triple(a: Int, b: Int, c: Int) -> Int:
    requires a >= -3 and a <= 4 and b >= -4 and b <= 3 and c >= -2 and c <= 3
    requires a + b >= {pivot} and b < c
    ensures result != {target}
    return a + ({sign}) * b - c
"""
                check(code, "triple", "E_COUNTEREXAMPLE" if target in reachable else "PROVED")
    # Nonintegral intercept and a negative divisor. The result cannot
    # equal an odd number, but each side of the threshold is attainable.
    even3 = """function even3(x: Int, y: Int, z: Int) -> Int:
    ensures result != -3
    return -2 * x + 2 * y + 2 * z
"""
    check(even3, "even3", "PROVED")
    check(even3.replace("!= -3", "!= -4"), "even3", "E_COUNTEREXAMPLE")

    # Moving code into a helper keeps the root contract. Its requires
    # clauses become obligations at calls, never assumptions on the root.
    extracted = """function step(x: Int) -> Int:
    requires x >= 0
    return x + 1

function next_number(x: Int) -> Int:
    requires x >= 0
    ensures result > x
    return step(x)
"""
    check(extracted, "next_number", "PROVED", "affine partitions")
    unsafe = extracted.replace("    requires x >= 0\n    ensures", "    ensures")
    check(unsafe, "next_number", "E_COUNTEREXAMPLE", "(-1): E_PRECONDITION")
    check(unsafe.replace("return step(x)", "return step(x + 99)"), "next_number",
          "E_COUNTEREXAMPLE", "(-100): E_PRECONDITION")
    check(extracted.replace("return x + 1", "return x - 1"), "next_number", "E_COUNTEREXAMPLE")
    check(extracted.replace("return x + 1", "ensures result > x + 1\n    return x + 1"),
          "next_number", "E_COUNTEREXAMPLE", "E_POSTCONDITION")
    check(extracted.replace("return x + 1", "assert x != 321\n    return x + 1"),
          "next_number", "E_COUNTEREXAMPLE", "(321): E_ASSERT")
    check(extracted.replace("    ensures result > x\n", "").replace("return x + 1",
          "ensures result > x\n    return x + 1"), "next_number", "E_PROOF_UNKNOWN", "no ensures")
    check(f"""function accept(x: Int) -> Bool:
    requires x != {huge}
    return true
function outer(x: Int) -> Int:
    requires accept(x)
    ensures result == x
    return x
""", "outer", "E_COUNTEREXAMPLE", f"({huge}): E_PRECONDITION")
    check(f"""function below(x: Int) -> Bool:
    return x < {huge}
function outer(x: Int) -> Int:
    requires below(x)
    ensures result < {huge}
    return x
""", "outer", "PROVED")
    check("""function smaller(x: Int, y: Int) -> Int:
    if x < y:
        return x
    return y
function selected(x: Int, y: Int) -> Int:
    ensures result <= x and result <= y
    return smaller(y, x)
""", "selected", "PROVED", "order representatives")
    check("""function add(a: Int, b: Int) -> Int:
    return a + b
function twice(x: Int) -> Int:
    return add(x, x)
function combine(x: Int) -> Int:
    ensures result == 4 * x + 2
    return add(twice(x), twice(x + 1))
""", "combine", "PROVED")
    check("""function bump(x: UInt[8]) -> UInt[8]:
    return x + 1
function shifted(x: UInt[8]) -> UInt[8]:
    ensures result > x
    return bump(x)
""", "shifted", "E_COUNTEREXAMPLE", "(255): E_OVERFLOW")
    check("""function select(x: Int, first: Bool) -> Int:
    if first:
        return x * 2
    return x - 100
function trial(x: Int, flag: Bool) -> Int:
    ensures result != 333
    return select(x, flag)
""", "trial", "E_COUNTEREXAMPLE", "(433, false)")
    check("""function hidden(x: Int) -> Int:
    ignore console.write_line("never run")
    return x
function caller(x: Int) -> Int:
    ensures result == x
    return hidden(x)
""", "caller", "E_PROOF_UNKNOWN")
    check("""function recurse(x: Int) -> Int:
    ensures result >= 0
    if x <= 0:
        return 0
    return recurse(x - 1)
""", "recurse", "E_PROOF_UNKNOWN", "recursive")

    def chain(count):
        return "".join(f"function f{i}(x: Int) -> Int:\n"
                       + ("    ensures result == x\n" if not i else "")
                       + ("    return x\n" if i + 1 == count else f"    return f{i+1}(x)\n")
                       for i in range(count))

    check(chain(32), "f0", "PROVED")
    check(chain(33), "f0", "E_PROOF_UNKNOWN", "depth")
    check("""function step(x: Int) -> Int:
    requires x >= 0
    return x + 1
function safe(x: Int) -> Int:
    ensures result > x
    if x < 0:
        return 0
    return step(x)
""", "safe", "PROVED")

    # Editing only the dependency changes the result. Uncalled functions
    # (including effectful ones) do not participate in this proof.
    helper = Path(work) / "helpers.lsyn"
    src.write_text("""from helpers import step
function next_number(x: Int) -> Int:
    requires x >= 0
    ensures result > x
    return step(x)
""")
    for requirement, body, failure in [
        ("x >= 0", "x + 1", None),
        ("x >= 1", "x + 1", "E_PRECONDITION"),
        ("x >= 0", "x - 1", "E_POSTCONDITION"),
        ("x >= 0", "x + 2", None),
    ]:
        helper.write_text(f"""public function step(x: Int) -> Int:
    requires {requirement}
    return {body}

public function unrelated():
    ignore console.write_line("never run")
""")
        p = subprocess.run([cli, "prove", src, "next_number"], capture_output=True,
                           text=True, cwd=work, timeout=20)
        if failure:
            assert p.returncode == 1 and failure in p.stderr and "E_COUNTEREXAMPLE" in p.stderr, p
            if failure == "E_PRECONDITION":
                assert "helpers.lsyn" in p.stderr and "called from:" in p.stderr and "contracts.lsyn" in p.stderr, p
        else:
            assert p.returncode == 0 and p.stdout.startswith("PROVED:"), p
        assert set(Path(work).iterdir()) == {src, helper}

    # Recheck the helper from disk after edits without touching the caller.
    step_source, caller = combined.split("\n\n")
    src.write_text("from helpers import add_index\n" + caller)
    for condition, expected in [("i < n", induction), ("i + 1 < n", "E_PRECONDITION"), ("i < n", induction)]:
        helper.write_text("public " + step_source.replace("i < n", condition) + "\n")
        p = subprocess.run([cli, "prove", src, "series"], cwd=work, capture_output=True, text=True, timeout=20)
        if expected == induction:
            assert p.returncode == 0 and induction in p.stdout, p
        else:
            assert p.returncode == 1 and "(1): E_PRECONDITION" in p.stderr, p
            assert "helpers.lsyn" in p.stderr and "called from:" in p.stderr and "contracts.lsyn" in p.stderr, p
        assert set(Path(work).iterdir()) == {src, helper}
