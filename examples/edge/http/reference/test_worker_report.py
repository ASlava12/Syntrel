"""Cross-check Syntrel medians and reject unpaired or malformed worker series."""
from decimal import Decimal, ROUND_HALF_UP
from fractions import Fraction
from pathlib import Path
from statistics import median
import csv
import os
import subprocess
import sys
import tempfile

import task_counters
import proc_workers

root = Path(__file__).parent
cli = sys.argv[1]
source = root / "worker_report.lsyn"


def percent(value):
    tenths = value * 1000 + Fraction(1, 2)
    n = tenths.numerator // tenths.denominator
    return f"{n // 10}.{n % 10}"


def expected(data, balance, paired):
    other = "baseline" if ",baseline," in data else "nginx"
    groups = {}
    reader = csv.DictReader(data.splitlines())
    split = "workers_user_s" in reader.fieldnames
    startup = "connect_all_ns" in reader.fieldnames
    client = "client_busy_ns" in reader.fieldnames
    scheduler = "workers_unix_calls" in reader.fieldnames
    stalled = "stalled_connections" in reader.fieldnames
    mixed = "field_connections" in reader.fieldnames
    pipeline = "pipeline" in reader.fieldnames
    affinity = "split_cpus" in reader.fieldnames
    for row in reader:
        key = tuple(row[name] for name in ("workers", "body_bytes", "connections"))
        if mixed:
            key += (row["field_connections"], row["field_bytes"])
        if stalled:
            key += (row["stalled_connections"],)
        if scheduler or client or startup or affinity:
            key += (row["client_threads"],)
        if pipeline:
            key += (row["pipeline"],)
        if affinity:
            key += (row["split_cpus"],)
        series = groups.setdefault(key, {"edge": [], other: []})
        series[row["server"]].append([Decimal(row["requests_per_s"]),
                                      Decimal(row["p99_ms"]) * 1000,
                                      Decimal(row["workers_rss_kib"])])
        if split:
            for field in ("workers_user_s", "workers_system_s"):
                ns = Decimal(row[field]) * 10**9 / Decimal(row["requests"])
                series[row["server"]][-1].append(ns.quantize(1, rounding=ROUND_HALF_UP))
        if scheduler:
            for field in ("workers_unix_calls", "workers_context_switches"):
                rate = Decimal(row[field]) * 1000 / Decimal(row["requests"])
                series[row["server"]][-1].append(rate.quantize(1, rounding=ROUND_HALF_UP))
        if client:
            elapsed = Decimal(row["client_elapsed_ns"])
            requests = Decimal(row["requests"])
            for field, denom in [("client_busy_ns", elapsed * int(row["client_threads"])),
                                 ("client_peak_ns", elapsed)]:
                utilization = Decimal(row[field]) * 1000 / denom
                series[row["server"]][-1].append(utilization.quantize(1, rounding=ROUND_HALF_UP))
            for field in ("client_busy_ns", "client_run_ns", "client_report_ns"):
                ns = Decimal(row[field]) / requests
                series[row["server"]][-1].append(ns.quantize(1, rounding=ROUND_HALF_UP))
        if startup:
            series[row["server"]][-1].extend([Decimal(row[k]) for k in ("connect_all_ns", "first_batch_all_ns")])
        if balance:
            loads = [int(x) for x in row["established"].split(";")]
            index = Fraction(1000 * sum(loads)**2, len(loads) * sum(x*x for x in loads))
            rounded = int(index + Fraction(1, 2))
            series[row["server"]][-1].extend([Decimal(max(loads)), Decimal(loads.count(0)),
                                               Decimal(row["peer_max_p99_ms"]) * 1000, Decimal(rounded)])
        if mixed:
            series[row["server"]][-1].extend([Decimal(row[k]) * 1000 for k in ("headers_p99_ms", "field_p99_ms")])
    lines = ["workers,body_bytes,connections,rounds,edge_rps_wins,edge_rps,nginx_rps,rps_pct,"
             "edge_p99_us,nginx_p99_us,p99_pct,edge_rss_kib,nginx_rss_kib,rss_pct"]
    if split:
        lines[0] += ",edge_user_ns,nginx_user_ns,edge_system_ns,nginx_system_ns"
    if scheduler:
        lines[0] += ",edge_unix_calls_per_1k,nginx_unix_calls_per_1k,edge_switches_per_1k,nginx_switches_per_1k"
    if client:
        for field in ("client_permille", "peak_permille", "client_busy_ns", "client_run_ns", "client_report_ns"):
            lines[0] += f",edge_{field},nginx_{field}"
    if startup:
        lines[0] += ",edge_connect_all_ns,nginx_connect_all_ns,edge_first_batch_all_ns,nginx_first_batch_all_ns"
    if balance:
        lines[0] += (",edge_peak_connections,nginx_peak_connections,edge_idle_workers,nginx_idle_workers,"
                     "edge_worst_peer_p99_us,nginx_worst_peer_p99_us,edge_balance_permille,nginx_balance_permille")
    if mixed:
        lines[0] = lines[0].replace(",rounds,", ",field_connections,field_bytes,rounds,")
        lines[0] += ",edge_headers_p99_us,nginx_headers_p99_us,edge_field_p99_us,nginx_field_p99_us"
    if stalled:
        lines[0] = lines[0].replace(",rounds,", ",stalled_connections,rounds,")
    if scheduler or client or startup or affinity:
        lines[0] = lines[0].replace(",rounds,", ",client_threads,rounds,")
    if pipeline:
        lines[0] = lines[0].replace(",rounds,", ",pipeline,rounds,")
    if affinity:
        lines[0] = lines[0].replace(",rounds,", ",split_cpus,rounds,")
    if paired:
        for name in ("rps", "p99", "rss"):
            for stat in ("min", "median", "max"):
                lines[0] += f",paired_{name}_{stat}_pct"
    lines[0] = lines[0].replace("nginx", other)
    for key, series in sorted(groups.items()):
        wins = sum(a[0] > b[0] for a, b in zip(series["edge"], series[other]))
        fields = [*key, str(len(series["edge"])), str(wins)]
        for i in range(3):
            a, b = [median(row[i] for row in series[name]) for name in ("edge", other)]
            ratio = (100 * a / b).quantize(Decimal("0.1"), rounding=ROUND_HALF_UP)
            fields.extend([format(a.normalize(), "f"), format(b.normalize(), "f"), str(ratio)])
        for i in range(3, len(series["edge"][0])):
            for name in ("edge", other):
                fields.append(format(median(row[i] for row in series[name]).normalize(), "f"))
        if paired:
            for i in range(3):
                ratios = [Fraction(a[i]) / Fraction(b[i]) for a, b in zip(series["edge"], series[other])]
                fields.extend(percent(fn(ratios)) for fn in (min, median, max))
        lines.append(",".join(fields))
    return "\n".join(lines) + "\n"


def verify(command, data, valid=True):
    p = subprocess.run(command, input=data, capture_output=True, text=True, timeout=30)
    if valid:
        assert (p.returncode, p.stdout, p.stderr) == (0, expected(data, "--balance" in command, "--paired" in command), ""), p
    else:
        assert p.returncode == 2 and not p.stdout and p.stderr, p


# Linux samples must not depend on the command name or include child CPU.
# Use synthetic procfs entries so this also runs on macOS.
with tempfile.TemporaryDirectory() as work:
    proc = Path(work)
    tick = os.sysconf("SC_CLK_TCK")
    for pid in ("7", "8", "9"):
        (proc / pid / "fd").mkdir(parents=True)
        (proc / pid / "status").write_bytes(b"Name:\ttest\nVmRSS:\t123 kB\n")
        stat = f"{pid} (a ) b\nc)) S 7 " + "0 " * 9 + f"{tick} {2 * tick} 50 60\n"
        (proc / pid / "stat").write_text(stat)
    (proc / "7/task/7").mkdir(parents=True)
    (proc / "7/task/7/children").write_text("8 9 ")
    assert proc_workers.sample(7, 2, True, proc) == (
        123, {"8": 123, "9": 123}, {"8": 3.0, "9": 3.0}, ",2.00,4.00")
    rollup = proc / "8/smaps_rollup"
    data = ("Rss: 100 kB\nPss: 70 kB\nPrivate_Clean: 11 kB\nPrivate_Dirty: 29 kB\n"
            "Shared_Clean: 55 kB\nShared_Dirty: 5 kB\nPss_Dirty: 30 kB\n")
    rollup.write_text(data)
    assert proc_workers.memory(8, proc) == (100, 70, 40, 60, "")
    rollup.write_text(data + "AnonHugePages: 12 kB\n")
    assert proc_workers.memory(8, proc) == (100, 70, 40, 60, 12)
    for invalid in [data[12:], data + "Pss: 8 kB\n", data.replace("70 kB", "70 MB")]:
        rollup.write_text(invalid)
        try:
            proc_workers.memory(8, proc)
        except RuntimeError:
            pass
        else:
            raise AssertionError("invalid memory snapshot accepted")
    (proc / "net").mkdir()
    with (proc / "net/tcp").open("w") as table:
        print("sl local_address rem_address st ... inode", file=table)
        for port, state, inode in [(80, "01", 11), (80, "0A", 12), (81, "01", 13), (80, "01", 14)]:
            print(f"0: 0100007F:{port:04X} 0100007F:5678 {state} 0 0 0 0 0 {inode}", file=table)
    for fd, inode in enumerate([11, 11, 12, 13]):
        (proc / "8/fd" / str(fd)).symlink_to(f"socket:[{inode}]")
    assert proc_workers.distribution(["8", "9"], 80, proc) == {"8": 1, "9": 0}
    (proc / "9/fd/0").symlink_to("socket:[11]")
    for call in (lambda: proc_workers.distribution(["8", "9"], 80, proc),
                 lambda: proc_workers.sample(7, 1, False, proc),
                 lambda: proc_workers.worker_ticks(stat.encode(), 11),
                 lambda: proc_workers.worker_ticks(stat.replace(" S ", " Z ").encode(), 7)):
        try:
            call()
        except RuntimeError:
            pass
        else:
            raise AssertionError("invalid procfs sample accepted")


if sys.platform == "linux":
    import socket
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        pid = str(os.getpid())
        addr = listener.getsockname()
        with socket.create_connection(addr, timeout=5) as client, listener.accept()[0] as peer:
            with peer.dup() as duplicate:
                assert proc_workers.distribution([pid], addr[1]) == {pid: 1}


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "report"
    subprocess.run([cli, "build", source, app], check=True, timeout=30)
    for name in ("adr-711-cpu-18.csv", "adr-711-cpu-2.csv", "adr-684-final.csv", "adr-691-final.csv", "adr-691-control.csv"):
        data = (root / name).read_text()
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            verify(cmd, data)
            verify([*cmd, "--balance"], data)
    for profile in ("initial", "repeat", "mixed", "warm"):
        data728 = (root / f"adr-728-{profile}.csv").read_text()
        verify([app, "--balance", "--paired"], data728)
    for profile in ("burst", "repeat", "small", "mixed", "large", "survey", "nginx"):
        verify([app, "--balance", "--paired"], (root / f"adr-732-{profile}.csv").read_text())
    for profile in ("summary", "mixed", "nginx"):
        verify([app, "--balance", "--paired"], (root / f"adr-733-{profile}.csv").read_text())
    for profile in ("summary", "mixed"):
        verify([app, "--balance", "--paired"], (root / f"adr-734-{profile}.csv").read_text())
    for profile in ("headers", "mixed"):
        verify([app, "--balance", "--paired"], (root / f"adr-735-{profile}.csv").read_text())
    verify([app, "--balance", "--paired"], (root / "adr-737-linux.csv").read_text())
    verify([app, "--balance", "--paired"], (root / "adr-744-edge.csv").read_text())
    for revision in (742, 743):
        for profile in ("candidate", "reference"):
            verify([app, "--balance", "--paired"], (root / f"adr-{revision}-{profile}.csv").read_text())
    for profile in ("candidate", "single", "nginx"):
        verify([app, "--balance", "--paired"], (root / f"adr-741-{profile}.csv").read_text())
    for profile in ("repeat", "nginx", "single"):
        verify([app, "--balance", "--paired"], (root / f"adr-740-{profile}.csv").read_text())
    rows = (root / "adr-740-nginx.csv").read_text().splitlines()[:3]
    ids = rows[1].split(",")[-1]
    pair = "\n".join(rows) + "\n"
    for invalid in ("", "0;1;2;3", "0;1;2;2;4", "1;0;2;3;4", "0;1;2;3;04", "0;1;2;3;4;"):
        verify([app], pair.replace(ids, invalid), False)
    sparse = "1;3;5;7;9"
    verify([app], pair.replace(ids, sparse, 1), False)
    verify([app], pair.replace(ids, sparse))
    # No timing options. The CPU list follows the optional pipeline depth.
    for depth in ("", ",1"):
        affinity_data = "\n".join(",".join(row.split(",")[:19]) + suffix for row, suffix in zip(
            rows, [",client_threads" + (",pipeline" if depth else "") + ",split_cpus",
                   *([f",4{depth},{sparse}"] * 2)])) + "\n"
        verify([app], affinity_data)
    for profile in ("repeat", "total"):
        verify([app, "--balance", "--paired"], (root / f"adr-739-{profile}.csv").read_text())
    for profile in ("738-compact", "738-nginx", "739-strip"):
        series = (root / f"adr-{profile}.csv").read_text()
        verify([app, "--balance", "--paired"], series)
        with (root / f"adr-{profile}-memory.csv").open() as details:
            rows = list(csv.DictReader(details))
        for record in csv.DictReader(series.splitlines()):
            group = [r for r in rows if all(r[k] == record[k] for k in ("round", "workers", "server"))]
            assert [r["role"] for r in group] == ["supervisor"] + ["worker"] * int(record["workers"])
            for sample in group:
                assert 0 < int(sample["pss_kib"]) <= int(sample["rss_kib"])
                assert int(sample["shared_kib"]) + int(sample["private_kib"]) == int(sample["rss_kib"])
            rows = [r for r in rows if r not in group]
        assert not rows
    for profile in ("cooldown", "warm", "nginx"):
        trial = (root / f"adr-731-{profile}.csv").read_text()
        verify([app, "--balance", "--paired"], trial)
    # Startup can be recorded independently of the scheduler and CPU clocks.
    startup_rows = list(csv.reader((root / "adr-731-cooldown.csv").read_text().splitlines()))[:3]

    def startup_series(cpu=False, scheduler=False, client=False):
        names = startup_rows[0]
        omit = set()
        if not (cpu or scheduler):
            omit.update(("workers_user_s", "workers_system_s"))
        if not scheduler:
            omit.update(("workers_unix_calls", "workers_context_switches"))
        if not client:
            omit.update(k for k in names if k.startswith("client_") and k != "client_threads")
        return "".join(",".join(v for k, v in zip(names, row) if k not in omit) + "\n" for row in startup_rows)

    for client_cpu in (False, True):
        for split, scheduler in ((False, False), (True, False), (True, True)):
            verify([app, "--paired"], startup_series(split, scheduler, client_cpu))
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify([*cmd, "--balance"], startup_series())
    head, a, b = startup_series().splitlines(keepends=True)
    for pair in ("0,1", "2,1", "1,", "-1,1", "1,18446744073709551616"):
        verify([app], head + a.rsplit(",", 2)[0] + "," + pair + "\n" + b, False)
    paired = (root / "adr-714-128.csv").read_text()
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify(cmd, paired)
        verify([*cmd, "--balance"], paired)
    header, edge, nginx, *rest = data.splitlines(keepends=True)
    # Equal peak and idle counts can conceal a different distribution.
    # Include an exact half (1000/16) and squares beyond UInt[64].
    def distribution(line, loads):
        fields = line.strip().split(",")
        fields[1], fields[3] = str(len(loads)), str(sum(loads))
        fields[18] = ";".join(map(str, loads))
        return ",".join(fields) + "\n"

    for left, right in [([1, 1, 4, 6], [2, 2, 2, 6]),
                        ([0] * 15 + [16], [1] * 16),
                        ([2**63, 2**63 - 1], [0, 2**64 - 1])]:
        trial = header + distribution(edge, left) + distribution(nginx, right)
        for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
            verify([*cmd, "--balance"], trial)
            verify(cmd, trial)
    verify([app], header + nginx + edge)
    baseline = nginx.replace(",nginx,", ",baseline,")
    verify([app, "--balance"], header + edge + baseline)
    verify([app], header + edge + baseline + nginx, False)
    verify([app], header + edge + baseline + (edge + nginx).replace(",14,", ",15,"), False)
    verify([app, "--unknown"], header + edge + nginx, False)
    for flag in ("--paired", "--balance"):
        verify([app, flag, flag], header + edge + nginx, False)
    verify([app, "--paired"], header + edge, False)
    verify([app, "--paired"], header + baseline + edge)
    # Reverse the server order every second round. Match by round within
    # a profile, never by sorting the two samples independently.
    def trials(rates):
        rows = [header]
        for number, (a, b) in enumerate(rates, 1):
            pair = []
            for row, rate in ((edge, a), (nginx, b)):
                fields = row.split(",")
                fields[0], fields[6] = str(number), str(rate)
                pair.append(",".join(fields))
            rows.extend(pair if number % 2 else reversed(pair))
        return "".join(rows)

    for rates in ([(1, 100), (100, 1)], [(10004, 10000), (10005, 10000)],
                  [(1, 3), (3, 5), (1, 2)], [(2**64 - 1, 2**64 - 2), (2**64 - 3, 2**64 - 1)]):
        verify([app, "--paired"], trials(rates))
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify([*cmd, "--paired"], (root / "adr-725-nginx.csv").read_text())
        verify([*cmd, "--paired", "--balance"], paired)
    verify([app, "--balance", "--paired"], (root / "adr-723-p8.csv").read_text())
    verify([app], header + edge + edge.replace(",edge,", ",nginx,"))
    verify([app], header + edge + nginx + rest[1], False)
    for bad in ("", header, edge + nginx, header + edge, header + nginx,
                header + edge + edge + nginx, data.rsplit("\n", 2)[0] + "\n"):
        verify([app], bad, False)
    for index, value in [(0, "2"), (1, "abc"), (2, "1KB"), (2, "15"), (3, ""),
                         (4, "baseline"), (5, "0"), (6, "+1"), (7, "0.12"),
                         (8, "0.001"), (11, "999.000"), (13, "0.000"), (14, "18446744073709551616"),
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

    mixed = (root / "adr-715-mix16.csv").read_text()
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify(cmd, mixed)
        verify([*cmd, "--balance"], mixed)
    plain = "".join(line.rsplit(",", 2)[0] + "\n" for line in mixed.splitlines())
    verify([app], plain)
    head, a, b, *_ = plain.splitlines(keepends=True)
    for index, value in [(19, "0"), (19, "128"), (19, "17"), (20, "16315"), (21, "0"),
                         (22, "0.01"), (23, "1"), (24, "bad")]:
        row = a.strip().split(",")
        row[index] = value
        verify([app], head + ",".join(row) + "\n" + b, False)
    more = (root / "adr-715-mix64.csv").read_text()
    verify([app, "--balance"], mixed + more.split("\n", 1)[1])
    verify([app], (root / "adr-715-nginx.csv").read_text())
    verify([app], (root / "adr-715-wide.csv").read_text())

    control = (root / "adr-716-s0.csv").read_text()
    stalled = (root / "adr-716-s8.csv").read_text()
    series = control + stalled.split("\n", 1)[1]
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify([*cmd, "--balance"], series)
    verify([app], stalled.replace(",136,8\n", ",136,7\n"), False)

    for name in ("single", "pair", "nginx"):
        verify([app, "--balance"], (root / f"adr-721-{name}.csv").read_text())

    for name in ("32", "small", "128", "repeat", "512", "mixed", "nginx"):
        verify([app, "--balance"], (root / f"adr-722-{name}.csv").read_text())

    for name in ("p1", "repeat", "nginx"):
        verify([app, "--balance"], (root / f"adr-723-{name}.csv").read_text())
    short = (root / "adr-723-p8.csv").read_text()
    deep = (root / "adr-723-p32.csv").read_text()
    pipelines = short + deep.split("\n", 1)[1]
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify([*cmd, "--balance"], pipelines)
    rows = short.splitlines()
    # The portable example omits both Darwin and client CPU counters.
    portable = [",".join(row[:19] + row[-1:]) for row in csv.reader(rows)]
    verify([app], "\n".join(portable) + "\n")
    for pos, value in [(-1, "0"), (-1, "bad"), (5, "17"), (9, "1"), (10, "7")]:
        broken = rows[1].split(",")
        broken[pos] = value
        verify([app], "\n".join([rows[0], ",".join(broken), *rows[2:]]) + "\n", False)
    # Reject mismatched depths even if both divide all counts.
    verify([app], short.replace(",8\n", ",4\n", 1), False)

    for name in ("128", "repeat", "long", "nginx"):
        verify([app, "--balance"], (root / f"adr-724-{name}.csv").read_text())

    cpu_data = (root / "adr-720-client.csv").read_text()
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify([*cmd, "--balance"], cpu_data)
    # Client measurements are also available without Darwin worker counters.
    for keep_split in (True, False):
        plain = list(csv.reader(cpu_data.splitlines()))
        for row in plain:
            del row[22:24]
            if not keep_split:
                del row[19:21]
        verify([app], "".join(",".join(row) + "\n" for row in plain))
    head, a, b, *_ = cpu_data.splitlines(keepends=True)
    for index, value in [(-5, "0"), (-5, "1"), (-4, "0"), (-3, "0"), (-2, "-1"), (-1, "")]:
        row = a.strip().split(",")
        row[index] = value
        verify([app], head + ",".join(row) + "\n" + b, False)

    scheduler = (root / "adr-719-scale.csv").read_text()
    for cmd in ([cli, "start", source], [cli, "start-jit", source], [app]):
        verify(cmd, scheduler)
        verify([*cmd, "--balance"], scheduler)
    verify([app, "--balance"], (root / "adr-719-cold.csv").read_text())
    threads = (root / "adr-719-threads.csv").read_text()
    verify([app, "--balance"], threads)
    collapsed = list(csv.reader(threads.splitlines()))
    for fields in collapsed[1:]:
        fields[-3] = "2"
    verify([app], "".join(",".join(row) + "\n" for row in collapsed), False)
    head, a, b, *_ = scheduler.splitlines(keepends=True)
    # Halfway values round up, and zero context switches is valid.
    fields = a.strip().split(",")
    fields[5] = "2000"
    fields[-2:] = ["1", "0"]
    verify([app], head + ",".join(fields) + "\n" + b)
    for count in ("0", "3", "8", "bad"):
        row = a.strip().split(",")
        row[-3] = count
        verify([app], head + ",".join(row) + "\n" + b, False)
    for value in ("-1,2", "1,", "1", "2,3,4", "0.01,2"):
        verify([app], head + a.rsplit(",", 2)[0] + "," + value + "\n" + b, False)
    verify([app], head.replace(",workers_user_s,workers_system_s", "") + a + b, False)

# PID order can differ between process and socket snapshots. Counters
# wrap independently on each worker before they are summed.
assert task_counters.deltas({"a": (2**31 - 1, -3), "b": (41, 12)},
                            {"b": (51, 22), "a": (-2**31, 1)}) == {"a": (1, 4), "b": (10, 10)}

def verify_worker_counters(series):
    with (root / f"adr-{series}-workers.csv").open() as details:
        rows = list(csv.DictReader(details))
    with (root / f"adr-{series}.csv").open() as summary:
        for record in csv.DictReader(summary):
            group = [r for r in rows if all(r[k] == record[k] for k in ("round", "workers", "server"))]
            assert len(group) == int(record["workers"])
            assert sorted(int(r["connections"]) for r in group) == sorted(map(int, record["established"].split(";")))
            assert sum(int(r["calls"]) for r in group) == int(record["workers_unix_calls"])
            assert sum(int(r["switches"]) for r in group) == int(record["workers_context_switches"])
            rows = [r for r in rows if r not in group]
    assert not rows


verify_worker_counters("732-survey")
verify_worker_counters("732-nginx")
verify_worker_counters("733-nginx")
assert task_counters.totals({"a": (2**31 - 1, -3), "b": (41, 12)},
                            {"b": (51, 22), "a": (-2**31, 1)}) == (11, 14)
for before, after in [({}, {}), ({"a": (0, 0)}, {"b": (0, 0)})]:
    try:
        task_counters.totals(before, after)
    except RuntimeError:
        pass
    else:
        raise AssertionError("invalid worker set")
if sys.platform == "darwin":
    pids = [str(os.getpid())]
    initial = task_counters.snapshot(pids)
    os.stat(source)
    calls, _ = task_counters.totals(initial, task_counters.snapshot(pids))
    assert calls > 0
