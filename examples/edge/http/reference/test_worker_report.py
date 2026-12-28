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
    reader = csv.DictReader(data.splitlines())
    split = "workers_user_s" in reader.fieldnames
    for row in reader:
        key = tuple(row[name] for name in ("workers", "body_bytes", "connections"))
        series = groups.setdefault(key, {"edge": [], "nginx": []})
        series[row["server"]].append([Decimal(row["requests_per_s"]),
                                      Decimal(row["p99_ms"]) * 1000,
                                      Decimal(row["workers_rss_kib"])])
        if split:
            for field in ("workers_user_s", "workers_system_s"):
                ns = Decimal(row[field]) * 10**9 / Decimal(row["requests"])
                series[row["server"]][-1].append(ns.quantize(1, rounding=ROUND_HALF_UP))
    lines = ["workers,body_bytes,connections,rounds,edge_rps_wins,edge_rps,nginx_rps,rps_pct,"
             "edge_p99_us,nginx_p99_us,p99_pct,edge_rss_kib,nginx_rss_kib,rss_pct"]
    if split:
        lines[0] += ",edge_user_ns,nginx_user_ns,edge_system_ns,nginx_system_ns"
    for key, series in groups.items():
        wins = sum(a[0] > b[0] for a, b in zip(series["edge"], series["nginx"]))
        fields = [*key, str(len(series["edge"])), str(wins)]
        for i in range(3):
            a, b = [median(row[i] for row in series[name]) for name in ("edge", "nginx")]
            ratio = (100 * a / b).quantize(Decimal("0.1"), rounding=ROUND_HALF_UP)
            fields.extend([format(a.normalize(), "f"), format(b.normalize(), "f"), str(ratio)])
        if split:
            for i in (3, 4):
                for name in ("edge", "nginx"):
                    fields.append(format(median(row[i] for row in series[name]).normalize(), "f"))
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
    for name in ("adr-711-cpu-18.csv", "adr-711-cpu-2.csv", "adr-684-final.csv", "adr-691-final.csv", "adr-691-control.csv"):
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

    split_header, a, b, *_ = (root / "adr-711-cpu-18.csv").read_text().splitlines(keepends=True)
    for malformed in (header + a + b, split_header + edge + nginx, split_header + a + nginx,
                      split_header + a + b.rstrip() + ",0.00\n"):
        verify([app], malformed, False)
    for index, value in [(16, "0.00"), (19, ""), (19, "-0.01"), (20, "1.1"),
                         (20, "0.000"), (19, "18446744073709551616.00")]:
        fields = a.strip().split(",")
        fields[index] = value
        verify([app], split_header + ",".join(fields) + "\n" + b, False)
    # Exact half nanosecond rounds up. Zero is valid for a short CPU sample.
    fields = a.strip().split(",")
    fields[5], fields[16], fields[19], fields[20] = "256000", "0.08", "0.08", "0.00"
    sample = ",".join(fields) + "\n"
    verify([app], split_header + sample + sample.replace(",edge,", ",nginx,"))
