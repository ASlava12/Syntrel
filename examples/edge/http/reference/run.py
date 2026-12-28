"""Loopback HTTP/1.1 comparison. Omit nginx and caddy with --baseline to compare two Edge builds."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from tcp_timing import timing_values

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("edge", type=Path)
parser.add_argument("nginx", type=Path, nargs="?")
parser.add_argument("caddy", type=Path, nargs="?")
parser.add_argument("client", type=Path)
parser.add_argument("--rounds", default=3, type=int)
parser.add_argument("--reverse", action="store_true", help="reverse the initial server order")
parser.add_argument("--duration", default="2s")
parser.add_argument("--baseline", type=Path, help="previous Edge executable to include in each round")
profile = parser.add_mutually_exclusive_group()
profile.add_argument("--field-bytes", type=int, help="use the parser benchmark profile with an X-Data field of this size")
profile.add_argument("--stalled", type=int, metavar="COUNT",
                     help="pause COUNT additional large responses while measuring ordinary peers")
profile.add_argument("--mixed", type=int, nargs=2, metavar=("COUNT", "WIDTH"),
                     help="COUNT peers send an X-Data field of WIDTH bytes, the rest send six headers")
profile.add_argument("--headers", action="store_true", help="send six HTTP headers instead of Host alone")
parser.add_argument("--tcp-timing", action="store_true", help="compare a timing build of Edge against a normal --baseline (workers only)")
parser.add_argument("--peer-stats", action="store_true", help="include request count range and p99 distribution across connections")
parser.add_argument("--pipeline", type=int, default=1, help="GET requests per batch on each connection")
parser.add_argument("--launcher", type=Path, help="compiled Edge workers launcher")
parser.add_argument("--baseline-client", type=Path, help="compare two load generators with the same Edge build")
parser.add_argument("--baseline-launcher", type=Path, help="compare two launchers with the same Edge build")
parser.add_argument("--cpu-split", action="store_true", help="include worker user and system CPU seconds (macOS, Linux)")
parser.add_argument("--startup", action="store_true",
                    help="time from the first connection attempt until all handshakes and first response batches finish")
parser.add_argument("--client-cpu", action="store_true", help="measure CPU used by the Syntrel load generator")
parser.add_argument("--worker-memory", type=Path, metavar="CSV",
                    help="write Linux smaps_rollup memory by process to a new CSV")
parser.add_argument("--worker-counters", type=Path, metavar="CSV",
                    help="write per-worker connection counts and scheduler deltas to a new CSV on macOS")
parser.add_argument("--scheduler", action="store_true",
                    help="include worker Unix calls, context switches and CPU split (macOS)")
parser.add_argument("--distribution", action="store_true", help="sample established connections per worker via lsof or Linux procfs")
parser.add_argument("--workers", type=int, nargs="+", help="compare Edge and nginx at each worker count")
parser.add_argument("--client-threads", type=int, choices=(1, 2, 4), default=1,
                    help="Syntrel client threads per run (default: 1)")
parser.add_argument("--split-cpus", action="store_true",
                    help="reserve one Linux CPU per client thread and run servers on the rest")
parser.add_argument("--connections", type=int, default=128, help="connections for --workers")
parser.add_argument("--body-bytes", type=int, default=14, help="response size for --workers")
args = parser.parse_args()
client_prefix = server_prefix = []
if args.split_cpus:
    if sys.platform != "linux" or not args.workers:
        parser.error("--split-cpus requires --workers on Linux")
    taskset = shutil.which("taskset")
    if not taskset:
        parser.error("--split-cpus requires taskset")
    available = sorted(os.sched_getaffinity(0))
    if len(available) <= args.client_threads:
        parser.error("--split-cpus needs at least one CPU left for the server")
    client_mask = ",".join(map(str, available[-args.client_threads:]))
    server_mask = ",".join(map(str, available[:-args.client_threads]))
    client_prefix = [taskset, "-c", client_mask]
    server_prefix = [taskset, "-c", server_mask]
    print(f"CPU affinity: client={client_mask} server={server_mask}", file=sys.stderr)
if args.field_bytes is not None and not 0 <= args.field_bytes <= 16314:
    parser.error("--field-bytes must be in 0..16314")
if args.client_threads > 1 and (not args.workers or args.client_threads > args.connections):
    parser.error("multiple client threads require --workers and at least one connection per thread")
if args.stalled is not None and (not args.workers or args.stalled < 0):
    parser.error("--stalled requires --workers and a nonnegative COUNT")
if args.mixed and (not args.workers or not 0 < args.mixed[0] < args.connections
                   or not 0 <= args.mixed[1] <= 16314):
    parser.error("--mixed requires --workers, 0 < COUNT < connections and 0 <= WIDTH <= 16314")
if args.pipeline < 1:
    parser.error("--pipeline must be positive")
if args.client_cpu and not args.workers:
    parser.error("--client-cpu requires --workers")
if args.worker_memory is not None and (not args.workers or sys.platform != "linux"):
    parser.error("--worker-memory requires --workers on Linux")
if args.worker_counters is not None:
    args.scheduler = args.distribution = True
if args.scheduler:
    if not args.workers or sys.platform != "darwin":
        parser.error("--scheduler requires --workers on macOS")
    import task_counters
    args.cpu_split = True
if sys.platform == "linux":
    import proc_workers
if args.cpu_split and (not args.workers or sys.platform not in ("darwin", "linux")):
    parser.error("--cpu-split requires --workers on macOS or Linux")
peer_columns = ",peer_min_requests,peer_max_requests,peer_min_p99_ms,peer_median_p99_ms,peer_max_p99_ms" if args.peer_stats else ""
extra = {}
if args.field_bytes is not None:
    extra["field_bytes"] = args.field_bytes
if args.split_cpus and not (args.client_cpu or args.startup):
    extra["client_threads"] = args.client_threads
if args.pipeline != 1:
    extra["pipeline"] = args.pipeline
if args.split_cpus:
    extra["split_cpus"] = ";".join(map(str, available))
if args.tcp_timing and (not args.workers or not args.baseline or args.pipeline != 1):
    parser.error("--tcp-timing requires --workers, --baseline and one outstanding request per connection")
timing_columns = [f"{phase}_p{q}_us" for phase in ("batch_read", "process", "write") for q in (50, 99)]
extra_columns = ",field_connections,field_bytes,headers_requests,headers_p99_ms,field_requests,field_p99_ms" if args.mixed else ""
if args.stalled is not None:
    extra_columns += ",stalled_connections"
if args.cpu_split:
    extra_columns += ",workers_user_s,workers_system_s"
if args.scheduler:
    extra_columns += ",client_threads,workers_unix_calls,workers_context_switches"
if args.client_cpu:
    if not args.scheduler:
        extra_columns += ",client_threads"
    extra_columns += ",client_elapsed_ns,client_busy_ns,client_peak_ns,client_run_ns,client_report_ns"
if args.startup:
    if args.workers and not (args.scheduler or args.client_cpu):
        extra_columns += ",client_threads"
    extra_columns += ",connect_all_ns,first_batch_all_ns"
extra_columns += "".join("," + key for key in extra)
if args.tcp_timing:
    extra_columns += "," + ",".join(timing_columns)
extra_values = "".join(f",{value}" for value in extra.values())
if (args.distribution or args.baseline_launcher or args.baseline_client) and not args.workers:
    parser.error("--distribution, --baseline-client and --baseline-launcher require --workers")
if args.workers:
    comparisons = (args.nginx, args.baseline, args.baseline_launcher, args.baseline_client)
    if (not args.launcher or sum(path is not None for path in comparisons) != 1
            or args.caddy is not None or min(args.workers) < 1
            or args.connections < 1 or args.body_bytes < 7 or args.rounds < 1):
        parser.error("use edge [nginx] client --launcher PATH --workers N ... with nginx, --baseline PATH, --baseline-client PATH or --baseline-launcher PATH")
paired = args.nginx is None
if not args.workers and ((args.nginx is None) != (args.caddy is None) or (paired and not args.baseline)):
    parser.error("supply both nginx and caddy or use --baseline with only edge and client")
if args.rounds < 1:
    parser.error("--rounds must be positive")


def cpu_seconds(elapsed):
    seconds = 0.0
    for value in elapsed.split(":"):
        seconds = seconds * 60 + float(value)
    return seconds


def process_sample(parent, count, split=False):
    if sys.platform == "linux":
        return proc_workers.sample(parent, count, split)
    fields = "pid=,ppid=,rss=,time=" + (",utime=,stime=" if split else "")
    rows = subprocess.check_output(["ps", "-ax", "-o", fields], text=True)
    user = system = 0.0
    supervisor = None
    rss = {}
    cpu = {}
    for row in rows.splitlines():
        pid, ppid, memory, elapsed, *parts = row.split()
        if int(pid) == parent:
            supervisor = int(memory)
        if int(ppid) == parent:
            rss[pid] = int(memory)
            cpu[pid] = cpu_seconds(elapsed)
            if split:
                u, s = parts
                user += cpu_seconds(u)
                system += cpu_seconds(s)
    if supervisor is None:
        raise RuntimeError("supervisor exited during sampling")
    if len(rss) != count:
        raise RuntimeError(f"expected {count} workers, got {len(rss)}")
    return supervisor, rss, cpu, (f",{user:.2f},{system:.2f}" if split else "")


def lsof_distribution(pids):
    counts = dict.fromkeys(pids, 0)
    rows = subprocess.check_output(["lsof", "-nP", "-a", "-p", ",".join(pids),
                                    "-iTCP", "-sTCP:ESTABLISHED", "-Fpf"], text=True, timeout=5)
    for line in rows.splitlines():
        if line.startswith("p"):
            pid = line[1:]
        elif line.startswith("f"):
            counts[pid] += 1
    return counts


def distribution(pids, port):
    counts = proc_workers.distribution(pids, port) if sys.platform == "linux" else lsof_distribution(pids)
    if sum(counts.values()) != args.connections + (args.stalled or 0):
        raise RuntimeError(f"incomplete connection sample: {counts}")
    return counts


def load(command, proc, count, details, port):
    if not args.workers:
        return subprocess.check_output(command, timeout=60, text=True).strip()
    if args.scheduler:
        _, initial, _, _ = process_sample(proc.pid, count)
        before = task_counters.snapshot(initial)
    # Sample RSS half a second after launching the client, before it closes its sockets.
    with ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(subprocess.check_output, command, timeout=60, text=True)
        time.sleep(.5)
        supervisor, rss, _, _ = process_sample(proc.pid, count)
        peers = ""
        if args.distribution:
            counts = distribution(rss, port)
            peers = "," + ";".join(str(n) for n in sorted(counts.values()))
        if args.worker_memory is not None:
            details.append(("supervisor", *proc_workers.memory(proc.pid)))
            details.extend(("worker", *proc_workers.memory(pid)) for pid in rss)
        if future.done():
            future.result()
            raise ValueError("use --duration 1s or longer for worker measurements")
        result = future.result().strip()
        if args.scheduler:
            after = task_counters.snapshot(rss)
            calls, switches = task_counters.totals(before, after)
            if details is not None:
                # Match by PID before sorting or discarding process identities.
                deltas = task_counters.deltas(before, after)
                details.extend((counts[p], *deltas[p]) for p in counts)
        _, _, cpu, breakdown = process_sample(proc.pid, count, args.cpu_split)
        if rss.keys() != cpu.keys():
            raise RuntimeError("worker group changed during the run")
    if args.scheduler:
        breakdown += f",{args.client_threads},{calls},{switches}"
    startup = ""
    if args.startup:
        result, connected, served = result.rsplit(",", 2)
        if not 0 < int(connected) <= int(served):
            raise ValueError("invalid connection or first response time")
        if not (args.scheduler or args.client_cpu):
            startup += f",{args.client_threads}"
        startup += f",{connected},{served}"
    if args.client_cpu:
        result, elapsed, busy, peak, run, summary = result.rsplit(",", 5)
        if not args.scheduler:
            breakdown += f",{args.client_threads}"
        breakdown += f",{elapsed},{busy},{peak},{run},{summary}"
    mix = ""
    if args.mixed:
        result, headers_n, headers_tail, field_n, field_tail = result.rsplit(",", 4)
        field_peers, width = args.mixed
        if int(headers_n) + int(field_n) != int(result.split(",", 1)[0]):
            raise ValueError("mixed client counts do not match request total")
        mix = f",{field_peers},{width},{headers_n},{headers_tail},{field_n},{field_tail}"
    if args.stalled is not None:
        mix = f",{args.stalled}"
    return f"{result},{sum(rss.values())},{supervisor},{sum(cpu.values()):.2f},{min(cpu.values()):.2f}{peers}{mix}{breakdown}{startup}"


def measure(directory, name, size, peers, workers=1, details=None):
    env = dict(os.environ, HOME=str(directory), XDG_CONFIG_HOME=str(directory),
               XDG_DATA_HOME=str(directory))
    env.pop("GOMAXPROCS", None)
    if name == "caddy1":
        env["GOMAXPROCS"] = "1"
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    addr = f"127.0.0.1:{port}"
    body = "Hello, " + "x" * (size - 7)
    (directory / "body").write_text(body)
    slow_location = ""
    if args.stalled is not None:
        slow = "z" * (4 * 1024 * 1024)
        (directory / "slowbody").write_text("Hello, " + slow)
        slow_location = "location = /slow { root .; try_files /slowbody =404; }"
    if name in ("edge", "baseline"):
        sites = [{"host": "alpha.test", "owner": "operator", "routes": [{"path": "/", "body": body[7:]}]}]
        if args.stalled is not None:
            sites[0]["routes"].append({"path": "/slow", "body": slow})
        (directory / "sites.json").write_text(json.dumps(sites))
        executable = args.baseline if name == "baseline" and args.baseline else args.edge
        cmd = [executable.resolve(), "--http-local", "sites.json"]
        if args.workers:
            launcher = args.baseline_launcher if name == "baseline" and args.baseline_launcher else args.launcher
            cmd = [launcher.resolve(), executable.resolve(), "sites.json",
                   "--workers", str(workers)]
    elif name == "nginx":
        (directory / "logs").mkdir(exist_ok=True)
        # Long literals exceed nginx's configuration token buffer. The client
        # and nginx can use the same body file for the large-response profile.
        response = f'return 200 "{body}";' if size <= 4092 else "root .; try_files /body =404;"
        (directory / "nginx.conf").write_text(f"""
daemon off;
master_process {"on" if args.workers else "off"};
worker_processes {workers};
error_log stderr warn;
events {{ worker_connections 1024; }}
http {{
    access_log off;
    keepalive_requests 10000000;
    server {{ listen {addr} default_server; server_name _; return 421; }}
    server {{ listen {addr}; server_name alpha.test; location = / {{ {response} }} {slow_location} }}
}}
""")
        cmd = [args.nginx.resolve(), "-p", str(directory) + "/", "-c", "nginx.conf"]
    else:
        route = {"match": [{"host": ["alpha.test"], "path": ["/"]}],
                 "handle": [{"handler": "static_response", "body": body,
                             "headers": {"Content-Type": ["text/plain; charset=utf-8"]}}]}
        server = {"listen": [addr], "automatic_https": {"disable": True},
                  "protocols": ["h1"], "routes": [route]}
        config = {"admin": {"disabled": True}, "apps": {"http": {"servers": {"test": server}}}}
        (directory / "config.json").write_text(json.dumps(config))
        cmd = [args.caddy.resolve(), "run", "--config", "config.json"]
    with subprocess.Popen(server_prefix + cmd, cwd=directory, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as proc:
        try:
            if name in ("edge", "baseline"):
                if not select.select([proc.stdout], [], [], 30)[0]:
                    raise TimeoutError("Edge startup")
                ready = proc.stdout.readline()
                if not ready:
                    raise RuntimeError(proc.stderr.read())
                port = int(ready.split(b":")[1])
            else:
                deadline = time.monotonic() + 10
                while True:
                    if proc.poll() is not None:
                        raise RuntimeError(proc.stderr.read())
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=1):
                            break
                    except ConnectionRefusedError:
                        if time.monotonic() > deadline:
                            raise TimeoutError(name)
                        time.sleep(.02)
            client = args.baseline_client if name == "baseline" and args.baseline_client else args.client
            command = [client.resolve(), str(port), str(peers), directory / "body", args.duration]
            if args.client_threads > 1:
                command.extend(["threads", str(args.client_threads)])
            if args.peer_stats:
                command.append("peer-stats")
            if args.client_cpu:
                command.append("client-cpu")
            if args.startup:
                command.append("startup")
            if args.pipeline != 1:
                command.extend(["pipeline", str(args.pipeline)])
            if args.stalled is not None:
                command.extend(["stalled", str(args.stalled), directory / "slowbody"])
            elif args.mixed:
                command.extend(["mixed", str(args.mixed[0]), str(args.mixed[1])])
            elif args.headers:
                command.append("headers")
            elif args.field_bytes is not None:
                command.extend(["field", str(args.field_bytes)])
            result = load(client_prefix + command, proc, workers, details, port)
            if proc.poll() is not None:
                raise RuntimeError(proc.stderr.read())
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=10)
    row = result.strip() + extra_values
    if args.tcp_timing:
        row += timing_values(directory, int(result.split(",")[0])) if name == "edge" else "," * len(timing_columns)
    return row


if args.workers:
    counters = None
    output = args.worker_counters or args.worker_memory
    if output is not None:
        option = "--worker-counters" if args.worker_counters else "--worker-memory"
        try:
            counters = output.open("x", encoding="utf-8")
        except OSError as exc:
            parser.error(f"{option}: {exc}")
        fields = "connections,calls,switches" if args.worker_counters else "role,rss_kib,pss_kib,private_kib,shared_kib,anon_huge_kib"
        print(f"round,workers,server,{fields}", file=counters, flush=True)
    print("round,workers,body_bytes,connections,server,requests,requests_per_s,p50_ms,p99_ms" + peer_columns + ","
          "workers_rss_kib,supervisor_rss_kib,workers_cpu_s,min_worker_cpu_s" + (",established" if args.distribution else "") + extra_columns, flush=True)
    other = "baseline" if paired else "nginx"
    order = (other, "edge") if args.reverse else ("edge", other)
    for i in range(args.rounds):
        counts = args.workers if i % 2 == 0 else reversed(args.workers)
        for count in counts:
            for name in (reversed(order) if i % 2 else order):
                with tempfile.TemporaryDirectory() as work:
                    details = [] if counters else None
                    row = measure(Path(work), name, args.body_bytes, args.connections, count, details)
                    if counters:
                        for sample in details:
                            print(i + 1, count, name, *sample, sep=",", file=counters)
                        counters.flush()
                    print(i + 1, count, args.body_bytes, args.connections, name, row, sep=",", flush=True)
    if counters:
        counters.close()
    sys.exit()

print("round,body_bytes,connections,server,requests,requests_per_s,p50_ms,p99_ms" + peer_columns + extra_columns, flush=True)
profiles = [(14, 32)] if paired else [(14, 1), (14, 32), (2048, 32)]
names = ["baseline", "edge"] if paired else ["edge", "nginx", "caddy1", "caddy"]
if args.baseline and not paired:
    names.append("baseline")
if args.reverse:
    names.reverse()
for size, peers in profiles:
    for i in range(args.rounds):
        for name in names[i % len(names):] + names[:i % len(names)]:
            with tempfile.TemporaryDirectory() as work:
                row = measure(Path(work), name, size, peers)
                print(i + 1, size, peers, name, row, sep=",", flush=True)
