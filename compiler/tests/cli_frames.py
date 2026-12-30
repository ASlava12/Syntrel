"""Page allocation, stale handles, and the freestanding object boundary."""
from itertools import permutations, product
from pathlib import Path
import subprocess
import sys
import tempfile

cli = sys.argv[1]
fixture = Path(__file__).parent / "fixtures/frames.lsyn"


def placements(mask, requests):
    # Independent reference, no gap ordering or grouping.
    taken = {mask}
    for size in requests:
        if size:
            runs = [((1 << size) - 1) << start for start in range(9 - size)]
            taken = {old | run for old in taken for run in runs if not old & run}
    return bool(taken)


def gap_cases():
    # Independent reference in page units. Sort all gaps, then truncate.
    def words(pairs):
        data = [str(x * 4096) for pair in pairs for x in pair]
        return f"Array::[UInt[64], {len(data)}]({', '.join(data)})"

    def expected(records, base=0, limit=32):
        cursor = base
        gaps = []
        for low, high in sorted(records):
            if (low, high) == (0, 0):
                continue
            if low < cursor or low >= high or high > limit:
                return "None"
            if low > cursor:
                gaps.append((cursor, low))
            cursor = high
        if cursor < limit:
            gaps.append((cursor, limit))
        gaps.sort(key=lambda pair: (pair[0] - pair[1], pair[0]))
        return f"Some({words((gaps + [(base, base)] * 5)[:5])})"

    yield "@test"
    yield "function ordered_gaps():"
    # Inserting a larger final gap must preserve earlier equal-size gaps.
    examples = list(permutations([(1, 2), (3, 4), (5, 6), (0, 0)]))
    for ranges in [[(i, i + 1) for i in range(1, 16, 2)],
                   [(0, 2), (2, 4), (6, 8), (9, 12), (13, 16), (20, 32)],
                   [(1, 5), (4, 6), (9, 12)], [(0, 2), (0, 2)], [(4, 4)], [(31, 33)]]:
        examples.extend([ranges, ranges[::-1], ranges[::2] + ranges[1::2]])
    for records in examples:
        yield f"    assert frames.free_ranges(0, 131072, {words(records)}) == {expected(records)}"

    # High addresses with all 64 slots active, then partial final batches
    # and empty slots at both ends. Include an overlap at each batch position.
    limit = (1 << 52) - 1
    base = limit - 128
    slots = [(base + 2 * i, base + 2 * i + 1) for i in range(64)]
    order = [(13 * i + 3) % 64 for i in range(64)]
    layouts = [slots, slots[:62] + [(0, 0)] * 2, slots[:63] + [(0, 0)]]
    for i in (0, 1, 2, 5, 62):
        overlap = slots.copy()
        overlap[i] = (slots[i][0], slots[i + 1][1])
        layouts.append(overlap)
    for layout in layouts:
        records = [layout[i] for i in order]
        yield (f"    assert frames.free_ranges({base * 4096}, {limit * 4096}, {words(records)})"
               f" == {expected(records, base, limit)}")
    sparse = [(0, 0)] * 64
    for i, record in zip((2, 8, 39, 61), (slots[50], slots[1], slots[62], slots[19])):
        sparse[i] = record
    yield (f"    assert frames.free_ranges({base * 4096}, {limit * 4096}, {words(sparse)})"
           f" == {expected(sparse, base, limit)}")


def run_cases():
    # The first feasible tuple in caller order determines the exact addresses.
    def words(values):
        return f"Array::[UInt[64], {len(values)}]({', '.join(map(str, values))})"

    yield "@test"
    yield "function reserved_gaps():"
    for sizes, requests in [
        ([16, 3, 1, 1, 1], [1, 1, 1, 16, 3]),
        ([17, 4, 2, 2, 2], [1, 3, 2, 16, 3]),
        ([2, 11, 3], [2, 4, 0, 5, 3]),
        ([2, 10, 3], [1, 5, 6]),
        ([5, 1, 5], [1, 5, 4, 1]),
        ([0, 8, 0], [1, 0, 2, 5]),
        ([7, 4, 2], [2, 3, 5, 3]),
        # Equal initial sizes need not mean equal remaining capacities.
        # A new prefix must forget all failed choices below it.
        ([3, 5, 5], [2, 2, 3, 3, 3]),
        ([3, 5, 5], [2, 0, 2, 3, 3, 3]),
        # Backtrack across consecutive absent requests, then re-enter.
        ([3, 5, 5], [2, 0, 0, 2, 3, 3, 3]),
        ([4, 4], [0, 0, 3, 0, 3, 2]),
        ([0, 0], [0, 0, 0]),
        ([5, 5, 5, 5, 5], [3, 3, 3, 3, 4, 4]),
        ([8, 3, 3, 2], [3, 2, 3, 0, 8]),
        ([4, 4, 4], [2, 2, 2, 2, 4]),
        ([6, 3, 3], [3, 2, 2, 2, 3]),
    ]:
        gaps = [edge * 4096 for i, size in enumerate(sizes, 1)
                for edge in (32 * i, 32 * i + size)]
        for direction in (0, 1):
            expected = "None"
            for assignment in product(range(len(sizes)), repeat=len(requests)):
                used = [0] * len(sizes)
                starts = []
                for i, count in zip(assignment, requests):
                    offset = sizes[i] - used[i] - count if direction else used[i]
                    starts.append(gaps[2 * i] + offset * 4096 if count else 0)
                    used[i] += count
                if all(n <= capacity for n, capacity in zip(used, sizes)):
                    expected = f"Some({words(starts)})"
                    break
            yield (f"    assert frames.plan_runs({words(gaps)}, {words(requests)}, "
                   f"{str(bool(direction)).lower()}) == {expected}")


with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "client.lsyn"
    # All requests fit individually, but any pair needs more than five
    # pages. Repeating symmetric subtrees used to cost over 78,000 steps.
    src.write_text("""from std import frames

function impossible() -> Bool:
    val gaps = Array::[UInt[64], 10](131072, 151552, 262144, 282624, 393216, 413696, 524288, 544768, 655360, 675840)
    val requests = Array::[UInt[64], 6](3, 3, 3, 3, 4, 4)
    return frames.plan_runs(gaps, requests) == None
""")
    for mode in ("run", "jit"):
        result = subprocess.check_output([cli, mode, "--steps", "3000", src, "impossible"], timeout=10)
        assert result.strip() == b"true", result
    # Compare exact addresses in both directions for every tuple in
    # [0, 4]^8. The first failing tuple is returned as a base-five number.
    exhaustive = fixture.with_name("frames_exhaustive.lsyn")
    result = subprocess.check_output([cli, "jit", "--steps", "30000000000", exhaustive, "main"], timeout=30)
    assert result.strip() == b"390625", result
    cases = [fixture.read_text(), "", *gap_cases(), "", *run_cases()]
    requests = [(1, 1, 1, 1, 0), (1, 2, 0, 2, 0), (1, 1, 2, 2, 0), (1, 1, 1, 2, 1)]
    for index, sizes in enumerate(requests):
        cases.extend(["", "@test", f"function layout_{index}():"])
        for mask in range(256):
            expected = str(placements(mask, sizes)).lower()
            args = ", ".join(map(str, (mask, *sizes[:4], expected, sizes[4])))
            cases.append(f"    assert check_runs({args}) == Some(true)")
    src.write_text("\n".join(cases) + "\n")
    for mode in ("--both", "--aot"):
        output = subprocess.check_output([cli, "test", mode, src], timeout=55)
        assert b"11 passed, 0 failed" in output, output[-200:]

    for text, code in [
        ("function fake() -> frames.Run:\n    return frames.Run(0, 0, 0, 1)", "E_VISIBILITY"),
        ("function duplicate() -> Option[Bool]:\n    var a = frames.pool(0, 4096)?\n"
         "    var b = a\n    return Some(a.allocate() == b.allocate())", "E_COPY"),
    ]:
        src.write_text("from std import frames\n" + text + "\n")
        p = subprocess.run([cli, "check", src], capture_output=True, timeout=10)
        assert p.returncode and code.encode() in p.stderr, p
    if b"riscv64-none\t" in subprocess.check_output([cli, "targets"]):
        for name in ("edges", "fragmented", "foreign", "high", "splits", "placement", "gaps", "pairs", "check_runs", "five_holes"):
            report = subprocess.check_output([cli, "emit-object", fixture, name, Path(work) / "frames.o",
                                              "riscv64-none", "--stack-guard", "--report"], timeout=15)
            assert b"runtime" not in report and b"undefined" not in report, report

    # Each record is a pair of words. Include Array[T, 0], where no
    # index is valid but the entire interval must still be returned.
    for capacity in range(65):
        src.write_text(f"""from std import frames

function empty_table():
    val records = array.fill(0 as UInt[64], {2 * capacity})
    val gaps = frames.free_ranges(0, 12288, records)
    assert gaps == Some(Array::[UInt[64], 10](0, 12288, 0, 0, 0, 0, 0, 0, 0, 0))
""")
        report = subprocess.check_output([cli, "step-bound", src, "empty_table"], text=True, timeout=10)
        budget = dict(line.split() for line in report.splitlines())["steps"]
        for mode in ("run", "jit"):
            subprocess.run([cli, mode, "--steps", budget, src, "empty_table"],
                           stdout=subprocess.PIPE, timeout=10, check=True)
