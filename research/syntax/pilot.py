#!/usr/bin/env python3
"""Generate a self-contained, offline participant questionnaire.

The exported HTML contains prompts and code, but not reference answers.
The six groups counterbalance two- and three-way comparisons independently.
"""
import json
import random
from pathlib import Path

HERE = Path(__file__).resolve().parent
VERSION = "syntax-pilot-0.2"


def assignment(group, layout, micro):
    if group not in range(1, 7):
        raise ValueError("group must be from 1 to 6")
    phases = []
    for name, collection in (("layout", layout), ("micro", micro)):
        tasks = []
        for i, task in enumerate(collection):
            choices = sorted(task["variants"])
            variant = choices[(group - 1 + i) % len(choices)]
            tasks.append({
                "id": task["id"], "phase": name, "variant": variant,
                "prompt": task["prompt"], "code": task["variants"][variant],
                "instruction": task.get("instruction", ""),
                "editing": task["id"] == "T10"
            })
        random.Random(1009 * group + (0 if name == "layout" else 1)).shuffle(tasks)
        phases.extend(tasks)
    return phases


def main():
    layout = json.loads((HERE / "stimuli.json").read_text())
    micro = json.loads((HERE / "micro-cases.json").read_text())
    groups = {str(g): assignment(g, layout, micro) for g in range(1, 7)}
    # Every participant sees each task once; every form is equally represented
    # across a complete cohort of six.
    assert all(len({task["id"] for task in tasks}) == 20 for tasks in groups.values())
    for case in layout + micro:
        seen = [next(t["variant"] for t in tasks if t["id"] == case["id"]) for tasks in groups.values()]
        assert all(seen.count(v) == 6 // len(case["variants"]) for v in case["variants"])
    payload = json.dumps({"version": VERSION, "groups": groups}, ensure_ascii=False).replace("<", "\\u003c")
    template = (HERE / "pilot-template.html").read_text()
    assert template.count("/*__PAYLOAD__*/") == 1
    (HERE / "pilot.html").write_text(template.replace("/*__PAYLOAD__*/", payload))
    print("Pilot generated: 6 balanced groups, 20 tasks each; no answer keys.")


if __name__ == "__main__":
    main()
