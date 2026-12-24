"""Run an isolated, bounded libFuzzer campaign. Keep only failure reproducers."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("driver", type=Path)
parser.add_argument("--runs", type=int, default=10000)
parser.add_argument("--seed", type=int, default=318)
args = parser.parse_args()
if args.runs < 1 or args.seed < 0:
    parser.error("expected a positive run count and a nonnegative seed")

examples = Path(__file__).resolve().parents[2] / "examples/working"
with tempfile.TemporaryDirectory(prefix="new-lang-fuzz-") as temp:
    corpus = Path(temp)
    for source in examples.glob("*.lang"):
        (corpus / source.name).write_bytes(source.read_bytes())
    # Include incomplete editor input alongside complete programs.
    (corpus / "index").write_text("xs[\n")
    (corpus / "binding").write_text("with val " * 64 + "item:\n    item.")
    (corpus / "scalar").write_text("function f(x: Int) -> Int:\n    return x ** 2\n")
    result = subprocess.run([args.driver.resolve(), f"-runs={args.runs}", f"-seed={args.seed}",
                             "-timeout=10", "-rss_limit_mb=1400", "-max_len=4096", corpus])
    raise SystemExit(result.returncode)
