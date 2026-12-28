"""Profile one local Edge build under the six-header client on macOS."""
import argparse
import json
from pathlib import Path
import select
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("edge", type=Path)
parser.add_argument("client", type=Path)
parser.add_argument("report", type=Path, help="new file for the macOS sample report")
parser.add_argument("--connections", type=int, default=32, help="concurrent connections (default: 32)")
args = parser.parse_args()
if args.connections < 1:
    parser.error("--connections must be positive")
if args.report.exists():
    parser.error("report already exists")

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    body = root / "body"
    body.write_bytes(b"Hello, xxxxxxx")
    sites = root / "sites.json"
    sites.write_text(json.dumps([{"host": "alpha.test", "owner": "operator",
                                  "routes": [{"path": "/", "body": "xxxxxxx"}]}]))
    with subprocess.Popen([args.edge.resolve(), "--http-local", sites], stdout=subprocess.PIPE) as server:
        try:
            if not select.select([server.stdout], [], [], 10)[0]:
                raise TimeoutError("Edge did not announce a port")
            port = int(server.stdout.readline().split(b":")[1])
            report = root / "edge.sample"
            with subprocess.Popen(["sample", str(server.pid), "4", "1", "-file", report]) as profiler:
                subprocess.run([args.client.resolve(), str(port), str(args.connections), body, "5s", "headers"],
                               check=True, timeout=20)
                if profiler.wait(timeout=10):
                    raise RuntimeError("sample failed")
            with args.report.open("xb") as output:
                output.write(report.read_bytes())
        finally:
            if server.poll() is None:
                server.terminate()
