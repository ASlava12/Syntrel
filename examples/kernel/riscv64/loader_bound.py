"""Cross-check the automatic RV64 loader budget against the MIR step graph."""
from graphlib import TopologicalSorter
from build_elf import loader_budget
from pathlib import Path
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
                             [tuple(map(int, site.split("|"))) for site in calls.split()])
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
        calls.add(fid, *(callee for _, _, _, targets in blocks.values() for site in targets for callee in site))
    totals, depths = {}, {}
    for fid in calls.static_order():
        name, blocks, automatic, _, parents = functions[fid]
        # The entry consumes one level. Sibling calls reuse their depth.
        depths[fid] = 1 + max((depths[t] for _, _, _, targets in blocks.values()
                               for site in targets for t in site), default=0)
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
            longest[i] = (charge + sum(max(totals[t] for t in site) for site in targets)
                          + max((longest[j] for j in edges if j not in cuts), default=0))
        totals[fid] = longest[0] + sum(longest[i] * count for i, count in cuts.items())
    return totals, depths


def check(cli):
    steps, depth, budget, levels = loader_budget(cli)
    text = subprocess.check_output([cli, "step-graph", src / "loader.lsyn", "validate"],
                                   text=True, timeout=20)
    functions = read_graph(text)
    totals, depths = costs(functions, {})
    if (steps, depth) != (totals[0], depths[0]):
        raise ValueError("Compiler and independent cost calculation disagree")
    for fid, (name, _, automatic, _, _) in functions.items():
        if automatic:
            print(name, totals[fid], "automatic visits", automatic)
    print(f"loader.validate {steps} / {budget}")
    print(f"loader.validate depth {depth} / {levels}")
    return steps


if __name__ == "__main__":
    check(sys.argv[1] if len(sys.argv) > 1 else "syntrel")
