#!/usr/bin/env python3
"""Render equivalent block-layout stimuli and compare *structural* metrics.

This is not a parser for the language and not a human usability experiment.
The canonical node tree defines equivalence by construction.
"""
import json
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
CASES = json.loads((HERE / "cases.json").read_text())
VARIANTS = ("A", "B", "C")
TOKEN = re.compile(r'"(?:\\.|[^"\\])*"|\w+|->|=>|\|>|==|>=|<=|!=|&&|\|\||[^\s]', re.UNICODE)


def render(nodes, variant, depth=0):
    lines = []
    for node in nodes:
        prefix = " " * (4 * depth)
        if isinstance(node, str):
            assert node and "\n" not in node
            lines.append(prefix + node)
        else:
            suffix = {"A": ":", "B": " {", "C": ""}[variant]
            lines.append(prefix + node["block"] + suffix)
            lines.extend(render(node["body"], variant, depth + 1))
            if variant != "A":
                lines.append(prefix + {"B": "}", "C": "end"}[variant])
    return lines


def normalize_layout(lines, variant):
    """Decode only our deliberately restricted layout vocabulary."""
    def parse(index, depth):
        nodes = []
        while index < len(lines):
            line = lines[index]
            width = len(line) - len(line.lstrip(" "))
            if width < depth * 4:
                break
            assert width == depth * 4, (variant, line)
            text = line.strip()
            if text in ("}", "end"):
                break
            # In this restricted fixture all blocks begin with these words.
            is_block = text.split()[0].rstrip(":") in {
                "def", "if", "else", "for", "match", "case", "struct", "enum"
            }
            if is_block:
                suffix = {"A": ":", "B": " {", "C": ""}[variant]
                assert not suffix or text.endswith(suffix)
                header = text[:-len(suffix)] if suffix else text
                children, index = parse(index + 1, depth + 1)
                assert children
                nodes.append({"block": header, "body": children})
                if variant != "A":
                    expected = " " * (4 * depth) + {"B": "}", "C": "end"}[variant]
                    assert lines[index] == expected, (variant, expected)
                    index += 1
            else:
                nodes.append(text)
                index += 1
        return nodes, index

    result, consumed = parse(0, 0)
    assert consumed == len(lines)
    return result


def metrics(lines):
    code = "\n".join(lines)
    return {
        "lines": len(lines),
        "nonspace_chars": len(re.sub(r"\s", "", code)),
        "lexemes": len(TOKEN.findall(code))
    }


def main():
    results = []
    stimuli = []
    for case in CASES:
        versions = {}
        for v in VARIANTS:
            lines = render(case["nodes"], v)
            assert normalize_layout(lines, v) == case["nodes"], (case["id"], v)
            code = "\n".join(lines)
            versions[v] = code
            results.append({"case": case["id"], "variant": v, **metrics(lines)})
        stimuli.append({k: case[k] for k in ("id", "domain", "prompt", "answer")} | {"variants": versions})

    totals = {
        v: {key: sum(r[key] for r in results if r["variant"] == v)
            for key in ("lines", "nonspace_chars", "lexemes")}
        for v in VARIANTS
    }
    report = {"cases": len(CASES), "roundtrip_checks": len(results), "totals": totals, "by_case": results}
    (HERE / "stimuli.json").write_text(json.dumps(stimuli, indent=2, ensure_ascii=False) + "\n")
    (HERE / "metrics.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")
    print(json.dumps(report["totals"], indent=2))
    print(f"{len(results)} layout roundtrip checks passed")

    micro = json.loads((HERE / "micro-cases.json").read_text())
    micro_report = [
        {"case": m["id"], "decision": m["decision"],
         "variants": {v: metrics(code.splitlines()) for v, code in m["variants"].items()}}
        for m in micro
    ]
    assert len({m["id"] for m in micro}) == len(micro)
    assert all(len(m["variants"]) >= 2 for m in micro)
    (HERE / "micro-metrics.json").write_text(json.dumps(micro_report, indent=2, ensure_ascii=False) + "\n")
    print(f"{len(micro)} micro-decisions, {sum(len(m['variants']) for m in micro)} forms measured (no semantic execution)")


if __name__ == "__main__":
    main()
