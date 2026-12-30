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
            blocks, automatic, local, parents = {}, {}, {}, {}
            functions[index] = tail, blocks, automatic, local, parents
        elif kind in ("visits", "visits_per_entry"):
            destination = automatic if kind == "visits" else local
            if index not in blocks or index in destination or int(tail) < 0:
                raise ValueError(line)
            destination[index] = int(tail)
        elif kind == "visits_le":
            if index not in local or index in parents or index == int(tail):
                raise ValueError(line)
            parents[index] = int(tail)
        elif kind == "block":
            cost, offset, edges, calls = tail.split("\t")
            blocks[index] = (int(cost), int(offset), list(map(int, edges.split())),
                             list(map(int, calls.split())))
        else:
            raise ValueError(line)
    for _, blocks, _, _, parents in functions.values():
        if any(parent not in blocks for parent in parents.values()):
            raise ValueError("Missing parent block for visit bound")
    return functions


def costs(functions, visits):
    # Split execution before each selected header. The rest must be a DAG.
    # Each invocation pays one entry segment plus one per header visit.
    calls = TopologicalSorter()
    for fid, (_, blocks, _, _, _) in functions.items():
        calls.add(fid, *(callee for _, _, _, targets in blocks.values() for callee in targets))
    totals, depths = {}, {}
    for fid in calls.static_order():
        name, blocks, automatic, _, parents = functions[fid]
        # The entry consumes one level. Sibling calls reuse their depth.
        depths[fid] = 1 + max((depths[t] for _, _, _, targets in blocks.values()
                               for t in targets), default=0)
        cuts = dict(automatic)
        for i, count in visits.get(name, {}).items():
            if i not in blocks or count < 0 or (i in automatic and count >= automatic[i]):
                raise ValueError(f"Invalid or redundant manual loop bound for {name}")
            cuts[i] = count
        # Relative bounds need a finite anchor. Never promote a per-entry
        # count to a total or use a child to bound its parent.
        order = TopologicalSorter({i: [parent] for i, parent in parents.items()})
        for i in order.static_order():
            if i in parents and parents[i] in cuts:
                limit = cuts[parents[i]]
                cuts[i] = min(cuts.get(i, limit), limit)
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


def loader_visits(functions, *, use_local=False, search_only=False):
    frames = (src.parents[2] / "stdlib/std/frames.lsyn").read_bytes()
    # The trip counts below are manual invariants. Require a review when
    # their source changes, even if the MIR still has the same loop headers.
    loader = (src / "loader.lsyn").read_bytes()
    reviewed = [frames[frames.index(b"public function plan_runs["):],
                loader[loader.index(b"function validate("):loader.index(b"function dispatch(")]]
    code = [line.partition(b"#")[0].rstrip() for part in reviewed for line in part.splitlines()]
    digest = sha256(b"\n".join(line for line in code if line)).hexdigest()
    if digest != "6050dd5990caaa3cbb3896ad323f367bcc14f55218f331d8d9512f36c43e3bdb":
        raise ValueError(f"Review ADR 1128 loop invariants after source change ({digest})")
    # Count header visits, including the final failed condition.
    gaps = 5
    # Up to three segment decisions, then one stack placement per prefix.
    # If two gaps admit the stack, the other also admits the final tables.
    prefixes = sum(gaps ** i for i in range(4)) + gaps ** 3
    name = "std::frames::plan_runs::[Array[Unit, 10], Array[Unit, 5]]"
    blocks, automatic, local, parents = next((b, a, l, p) for n, b, a, l, p in functions.values() if n == name)
    headers = {j for i, (_, _, edges, _) in blocks.items() for j in edges if j <= i}

    def header(marker):
        matches = [i for i, (_, off, _, _) in blocks.items()
                   if i in headers and frames.startswith(marker, off)]
        if len(matches) != 1:
            raise ValueError(f"Review loop bound for {name} {marker!r}: {matches}")
        return matches[0]

    search = header(b"while depth < N:")
    rollback = header(b"while true:")
    generic = 1 + (gaps + 1) * sum(gaps ** i for i in range(5))
    if automatic.get(search) != generic or automatic.get(rollback) != generic:
        raise ValueError(f"Review generic DFS bounds for {name}: {automatic}")
    search_visits = prefixes * (gaps + 1) + 1
    if search_only:
        if parents.get(rollback) != search:
            raise ValueError("Missing rollback bound relative to the search loop")
        return {name: {search: search_visits}}
    # Each prefix exhausts its choices at most once. The compiler bounds
    # a single rollback, but cannot infer how many times it starts.
    if use_local:
        if rollback not in local:
            raise ValueError("Missing per-entry bound for plan_runs rollback")
        rollback_visits = prefixes * local[rollback]
    else:
        # Tighter independent argument: each decrement removes one prefix
        # (even a zero request), with one final visit for the root.
        rollback_visits = prefixes
    return {name: {search: search_visits, rollback: rollback_visits}}


def check(cli):
    text = subprocess.check_output([cli, "step-graph", src / "loader.lsyn", "validate"],
                                   text=True, timeout=20)
    functions = read_graph(text)
    # For arbitrary request sizes all five choices may be available at
    # every level. Cross-check this unconditional bound before using the
    # tighter constraints imposed by this particular loader.
    generic, generic_depths = costs(functions, {})
    report = subprocess.check_output([cli, "step-bound", src / "loader.lsyn", "validate"],
                                     text=True, timeout=20)
    if report != f"steps\t{generic[0]}\ncall_depth\t{generic_depths[0]}\n":
        raise ValueError("Compiler and independent cost calculation disagree")
    print(f"loader.validate without loader invariants {generic[0]}")
    visits = loader_visits(functions)
    totals, depths = costs(functions, visits)
    local_totals, _ = costs(functions, loader_visits(functions, use_local=True))
    search_totals, _ = costs(functions, loader_visits(functions, search_only=True))
    for fid, (name, _, automatic, local, parents) in functions.items():
        if name in visits or "free_ranges::" in name:
            print(name, totals[fid], "automatic visits", automatic, "per entry", local, "bounded by", parents)
    assembly = (src / "elf.S").read_text()
    limits = re.findall(r"li a4, (\d+)\s+li a5, (\d+)\s+addi a6, sp, 1016\s+"
                        r"la a7, stack_bottom\s+call syntrel_entry_stack_as_validate\b", assembly)
    if len(limits) != 1:
        raise ValueError("Review loader ABI and kernel step limit")
    budget, depth = map(int, limits[0])
    print(f"loader.validate {totals[0]} / {budget}")
    print(f"loader.validate using per-entry rollback {local_totals[0]} / {budget}")
    print(f"loader.validate using search bound alone {search_totals[0]} / {budget}")
    print(f"loader.validate depth {depths[0]} / {depth}")
    if depths[0] > depth:
        raise ValueError("Loader call depth exceeds kernel limit")
    if max(totals[0], local_totals[0], search_totals[0]) > budget:
        raise ValueError("Loader step bound exceeds kernel budget")
    return totals[0]


if __name__ == "__main__":
    check(sys.argv[1] if len(sys.argv) > 1 else "syntrel")
