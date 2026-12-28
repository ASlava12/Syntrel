"""Cross-check Syntrel medians and reject unpaired or malformed worker series."""
from decimal import Decimal, ROUND_HALF_UP
from pathlib import Path
from statistics import median
import csv
import subprocess
import sys
import tempfile

root = Path(__file__).parent
cli = sys.argv[1]
source = root / "worker_report.lsyn"


def expected(data):
    groups = {}
    for row in csv.DictReader(data.splitlines()):
        key = tuple(row[name] for name in ("workers", "body_bytes", "connections"))
        series = groups.setdefault(key, {"edge": [], "nginx": []})
        series[row["server"]].append([Decimal(row["requests_per_s"]),
                                      Decimal(row["p99_ms"]) * 1000,
                                      Decimal(row["workers_rss_kib"])])
    lines = ["workers,body_bytes,connections,rounds,edge_rps_wins,edge_rps,nginx_rps,rps_pct,"
             "edge_p99_us,nginx_p99_us,p99_pct,edge_rss_kib,nginx_rss_kib,rss_pct"]
    for key, series in groups.items():
        wins = sum(a[0] > b[0] for a, b in zip(series["edge"], series["nginx"]))
        fields = [*key, str(len(series["edge"])), str(wins)]
        for i in range(3):
            a, b = [median(row[i] for row in series[name]) for name in ("edge", "nginx")]
            ratio = (100 * a / b).quantize(Decimal("0.1"), rounding=ROUND_HALF_UP)
            fields.extend([format(a.normalize(), "f"), format(b.normalize(), "f"), str(ratio)])
        lines.append(",".join(fields))
    return "\n".join(lines) + "\n"


def verify(command, data, valid=True):
    p = subprocess.run(command, input=data, capture_output=True, text=True, timeout=30)
    if valid:
        assert (p.returncode, p.stdout, p.stderr) == (0, expected(data), ""), p
    else:
        assert p.returncode == 2 and not p.stdout and p.stderr, p


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "report"
    subprocess.run([cli, "build", source, app], check=True, timeout=30)
    for name in ("adr-684-final.csv", "adr-691-final.csv", "adr-691-control.csv"):
        data = (root / name).read_text()
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            verify(cmd, data)
    header, edge, nginx, *rest = data.splitlines(keepends=True)
    verify([app], header + nginx + edge)
    verify([app], header + edge + edge.replace(",edge,", ",nginx,"))
    verify([app], header + edge + nginx + rest[1], False)
    for bad in ("", header, edge + nginx, header + edge, header + nginx,
                header + edge + edge + nginx, data.rsplit("\n", 2)[0] + "\n"):
        verify([app], bad, False)
    for index, value in [(0, "2"), (1, "abc"), (2, "1KB"), (2, "15"), (3, ""),
                         (4, "baseline"), (5, "0"), (6, "+1"), (7, "0.12"),
                         (8, "0.001"), (14, "18446744073709551616"),
                         (18, "127"), (18, "64;64"), (18, "128,extra")]:
        fields = edge.strip().split(",")
        fields[index] = value
        verify([app], header + ",".join(fields) + "\n" + nginx, False)
