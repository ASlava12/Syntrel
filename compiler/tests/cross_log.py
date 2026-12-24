"""Run the same log processor corpus with one isolated container per build."""
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from log_corpus import corpus, record
from log_reference import summarize


def cases():
    yield from corpus()
    # Read past typical pipe capacity, then fail without publishing a partial report.
    yield (record("a" * 994) + b"\n") * 128 + b"x" * 8193


binary = Path(sys.argv[1])
runner = os.environ.get("LANG_X86_64_RUNNER") if binary.name.startswith("x86_64-") else None
with tempfile.TemporaryDirectory(dir=binary.parent) as tmp:
    for count, data in enumerate(cases(), 1):
        expected = summarize(io.BytesIO(data))
        if runner:
            result = subprocess.run([runner, binary], input=data, capture_output=True, timeout=40)
            if (result.returncode, result.stdout, result.stderr) != expected:
                raise AssertionError((binary, count, expected, result))
            continue
        base = Path(tmp) / str(count)
        base.with_suffix(".in").write_bytes(data)
        base.with_suffix(".status").write_text(str(expected[0]))
        base.with_suffix(".out").write_bytes(expected[1])
        base.with_suffix(".err").write_bytes(expected[2])

    if not runner:
        env = []
        reserve = os.environ.get("LANG_CROSS_QEMU_RESERVED_VA")
        if reserve and binary.name.startswith("x86_64-"):
            env = ["-e", f"QEMU_RESERVED_VA={reserve}"]
        subprocess.run([
            "docker", "run", *env, "--pull", "never", "--rm", "--network", "none", "--read-only",
            "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--tmpfs", "/tmp:size=4m",
            "--mount", f"type=bind,source={binary.parent},target=/artifacts,readonly",
            "--entrypoint", "/bin/sh", sys.argv[2], "-ec", """
            cd "/artifacts/$2"
            for input in *.in; do
                base=${input%.in}
                for mode in file stdin pipe; do
                    status=0
                    if [ "$mode" = file ]; then
                        "$1" "$input" </dev/null >/tmp/out 2>/tmp/err || status=$?
                    elif [ "$mode" = pipe ]; then
                        cat "$input" | "$1" >/tmp/out 2>/tmp/err || status=$?
                    else
                        "$1" <"$input" >/tmp/out 2>/tmp/err || status=$?
                    fi
                    if ! { test "$status" = "$(cat "$base.status")" &&
                           cmp /tmp/out "$base.out" && cmp /tmp/err "$base.err"; }; then
                        echo "$1 case $base $mode failed with status $status" >&2
                        cat /tmp/err >&2
                        exit 1
                    fi
                done
            done
            """, "cross-log", f"/artifacts/{binary.name}", Path(tmp).name
        ], check=True, timeout=120)
    modes = "stdin" if runner else "file, redirected stdin and pipe"
    print(f"{binary.name}: {count} JSON Lines cases passed ({modes})")
