"""Sample RSS at readiness and after atomic replacements. Verify every response."""
import argparse
import csv
import http.client
import json
from pathlib import Path
import select
import subprocess
import sys
import tempfile


def trial(worker, work, many):
    manifest = work / "live.json"

    def publish(i):
        if many:
            routes = [{"path": f"/{j}", "body": "z" * 7} for j in range(20000)]
        else:
            width = 4 * 1024 * 1024 if i <= 8 else 7
            routes = [{"path": "/", "body": chr(65 + i) * width}]
        value = json.dumps([{"host": "alpha.test", "owner": "operator", "routes": routes}])
        draft = work / "next.json"
        invalid = i in (3, 6)
        draft.write_text(value[:-1] if invalid else value)
        draft.replace(manifest)
        return None if invalid else ("Hello, " + routes[-1]["body"]).encode()

    def notice():
        if not select.select([server.stdout], [], [], 10)[0]:
            raise TimeoutError("waiting for snapshot")
        return server.stdout.readline().strip()

    expected = publish(0)
    with subprocess.Popen([worker, "--http-local", manifest], stdout=subprocess.PIPE) as server:
        try:
            port = int(notice().split(b":")[1])
            for i in range(1 if many else 11):
                event = b"ready"
                if i:
                    candidate = publish(i)
                    event = notice()
                    if candidate is None:
                        assert event == b"rejected", event
                    else:
                        assert event == b"reloaded", event
                        expected = candidate
                rss = int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(server.pid)]))
                client = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
                try:
                    client.request("GET", "/19999" if many else "/", headers={"Host": "alpha.test"})
                    response = client.getresponse()
                    assert response.status == 200 and response.read() == expected
                finally:
                    client.close()
                yield i, event.decode(), rss
        finally:
            if server.poll() is None:
                server.terminate()


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
parser.add_argument("--rounds", type=int, default=4)
args = parser.parse_args()
if args.rounds < 1:
    parser.error("rounds must be positive")
programs = [("before", args.before.resolve()), ("after", args.after.resolve())]
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(("round", "build", "routes", "publication", "event", "rss_kib"))
with tempfile.TemporaryDirectory() as temp:
    for r in range(1, args.rounds + 1):
        for name, app in programs:
            for many in (True, False):
                for record in trial(app, Path(temp), many):
                    out.writerow((r, name, 20000 if many else 1, *record))
        programs.reverse()
