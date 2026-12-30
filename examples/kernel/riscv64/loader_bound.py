"""Conservative MIR step and call depth bounds under the RV64 loader invariants in ADR 1128."""
from graphlib import TopologicalSorter
from hashlib import sha256
from pathlib import Path
import re
import subprocess
import sys

src = Path(__file__).resolve().parent


def read_graph(text):
    functions = {}
    for line in text.splitlines():
        kind, index, tail = line.split("\t", 2)
        index = int(index)
        if kind == "function":
            blocks, automatic, local = {}, {}, {}
            functions[index] = tail, blocks, automatic, local
        elif kind in ("visits", "visits_per_entry"):
            if index not in blocks or index in automatic or index in local or int(tail) < 0:
                raise ValueError(line)
            destination = automatic if kind == "visits" else local
            destination[index] = int(tail)
        elif kind == "block":
            cost, offset, edges, calls = tail.split("\t")
            blocks[index] = (int(cost), int(offset), list(map(int, edges.split())),
                             list(map(int, calls.split())))
        else:
            raise ValueError(line)
    return functions


def costs(functions, visits):
    # Split execution before each selected header. The rest must be a DAG.
    # Each invocation pays one entry segment plus one per header visit.
    calls = TopologicalSorter()
    for fid, (_, blocks, _, _) in functions.items():
        calls.add(fid, *(callee for _, _, _, targets in blocks.values() for callee in targets))
    totals, depths = {}, {}
    for fid in calls.static_order():
        name, blocks, automatic, _ = functions[fid]
        # The entry consumes one level. Sibling calls reuse their depth.
        depths[fid] = 1 + max((depths[t] for _, _, _, targets in blocks.values()
                               for t in targets), default=0)
        cuts = dict(visits.get(name, {}))
        if cuts.keys() & automatic.keys():
            raise ValueError(f"Redundant manual loop bound for {name}")
        cuts.update(automatic)
        segments = TopologicalSorter()
        for i, (_, _, edges, _) in blocks.items():
            segments.add(i, *(j for j in edges if j not in cuts))
        longest = {}
        for i in segments.static_order():
            charge, _, edges, targets = blocks[i]
            longest[i] = (charge + sum(totals[t] for t in targets)
                          + max((longest[j] for j in edges if j not in cuts), default=0))
        totals[fid] = longest[0] + sum(longest[i] * count for i, count in cuts.items())
    return totals, depths


def loader_visits(functions):
    frames = (src.parents[2] / "stdlib/std/frames.lsyn").read_bytes()
    # The trip counts below are manual invariants. Require a review when
    # their source changes, even if the MIR still has the same loop headers.
    loader = (src / "loader.lsyn").read_bytes()
    reviewed = [frames[frames.index(b"public function free_ranges["):frames.index(b"public function place_pair(")],
                frames[frames.index(b"public function plan_runs["):],
                loader[loader.index(b"function validate("):loader.index(b"function dispatch(")]]
    code = [line.partition(b"#")[0].rstrip() for part in reviewed for line in part.splitlines()]
    digest = sha256(b"\n".join(line for line in code if line)).hexdigest()
    if digest != "84022b0f896509b2dcef195d59f7221bc5bde364ea7fb5c355f74372ede54a02":
        raise ValueError(f"Review ADR 1128 loop invariants after source change ({digest})")
    # Count header visits, including the final failed condition.
    records = 40
    gaps = 5
    batches = (records + 2) // 3
    # Up to three segment decisions, then one stack placement per prefix.
    # If two gaps admit the stack, the other also admits the final tables.
    prefixes = sum(gaps ** i for i in range(4)) + gaps ** 3
    loops = {
        "free_ranges::[Array[Unit, 80]]": {
            b"while true:": records + 1,
            b"while i < end:": None,
            b"while bits != 0:": None,
            b"and left < right:": None,
        },
        "plan_runs::[Array[Unit, 10], Array[Unit, 5]]": {
            b"while depth < N:": prefixes * (gaps + 1) + 1,
            # Each decrement removes one prefix (even a zero request).
            # The root accounts for one additional visit on exhaustion.
            b"while true:": prefixes,
        },
    }
    # Each record and the trailing gap can start at most one insertion.
    # Both inner loop costs come from the compiler, not the table sizes.
    entries = {b"while bits != 0:": batches, b"and left < right:": records + 1}
    by_name = {name: (blocks, local) for name, blocks, _, local in functions.values()}
    visits = {}
    for suffix, limits in loops.items():
        name = "std::frames::" + suffix
        blocks, local = by_name[name]
        visits[name] = {}
        headers = {j for i, (_, _, edges, _) in blocks.items() for j in edges if j <= i}
        for marker, count in limits.items():
            matches = [i for i, (_, off, _, _) in blocks.items()
                       if i in headers and frames.startswith(marker, off)]
            if len(matches) != 1:
                raise ValueError(f"Review loop bound for {name} {marker!r}: {matches}")
            header = matches[0]
            if count is None:
                if header not in local:
                    raise ValueError(f"Missing per-entry bound for {name} {marker!r}")
                if marker == b"while i < end:":
                    # Ordered mode is invariant. On a break, both cursors
                    # carry over without widening, so all restarts share
                    # one interval. Charge one initial test per restart and
                    # a single scan's backedges across the whole traversal.
                    count = records + local[header] - 1
                else:
                    count = entries[marker] * local[header]
            visits[name][header] = count
    return visits


def check(cli):
    text = subprocess.check_output([cli, "step-graph", src / "loader.lsyn", "validate"],
                                   text=True, timeout=20)
    functions = read_graph(text)
    visits = loader_visits(functions)
    totals, depths = costs(functions, visits)
    for fid, (name, _, automatic, local) in functions.items():
        if name in visits:
            print(name, totals[fid], "automatic visits", automatic, "per entry", local)
    assembly = (src / "elf.S").read_text()
    limits = re.findall(r"li a4, (\d+)\s+li a5, (\d+)\s+addi a6, sp, 1016\s+"
                        r"la a7, stack_bottom\s+call syntrel_entry_stack_as_validate\b", assembly)
    if len(limits) != 1:
        raise ValueError("Review loader ABI and kernel step limit")
    budget, depth = map(int, limits[0])
    print(f"loader.validate {totals[0]} / {budget}")
    print(f"loader.validate depth {depths[0]} / {depth}")
    if depths[0] > depth:
        raise ValueError("Loader call depth exceeds kernel limit")
    if totals[0] > budget:
        raise ValueError("Loader step bound exceeds kernel budget")
    return totals[0]


if __name__ == "__main__":
    check(sys.argv[1] if len(sys.argv) > 1 else "syntrel")
