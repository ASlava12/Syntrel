"""Sample the benchmark's single-threaded supervisor and its Linux workers."""
import os
from pathlib import Path


def rss_kib(status):
    for line in status.splitlines():
        if line.startswith(b"VmRSS:"):
            _, value, unit = line.split()
            if unit == b"kB":
                return int(value)
    raise RuntimeError("missing worker VmRSS")


def worker_ticks(stat, parent):
    # comm can contain spaces, newlines and parentheses. The suffix starts
    # at field 3 (state), so utime and stime are offsets 11 and 12.
    fields = stat.rpartition(b")")[2].split()
    if len(fields) < 13 or fields[0] == b"Z" or int(fields[1]) != parent:
        raise RuntimeError("worker exited or changed parent")
    return int(fields[11]), int(fields[12])


def sample(parent, count, split, proc=Path("/proc")):
    tick = os.sysconf("SC_CLK_TCK")
    leader = proc / str(parent)
    children = (leader / "task" / str(parent) / "children").read_text().split()
    if len(set(children)) != count or len(children) != count:
        raise RuntimeError(f"expected {count} workers, got {children}")
    rss, cpu = {}, {}
    user = system = 0
    for pid in children:
        worker = proc / pid
        rss[pid] = rss_kib((worker / "status").read_bytes())
        u, s = worker_ticks((worker / "stat").read_bytes(), parent)
        user += u
        system += s
        cpu[pid] = (u + s) / tick
    supervisor = rss_kib((leader / "status").read_bytes())
    return supervisor, rss, cpu, (f",{user / tick:.2f},{system / tick:.2f}" if split else "")


def distribution(pids, port, proc=Path("/proc")):
    # Only the IPv4 server side of the loopback connection is relevant.
    with (proc / "net/tcp").open() as table:
        next(table)
        established = set()
        for row in table:
            fields = row.split()
            if fields[3] == "01" and int(fields[1].split(":")[1], 16) == port and fields[9] != "0":
                established.add(f"socket:[{fields[9]}]")
    counts = {}
    seen = set()
    for pid in pids:
        owned = set()
        for fd in (proc / pid / "fd").iterdir():
            try:
                target = os.readlink(fd)
            except FileNotFoundError:
                continue  # A transient descriptor closed during the snapshot.
            if target in established:
                owned.add(target)
        if seen & owned:
            raise RuntimeError("established socket shared between workers")
        seen.update(owned)
        counts[pid] = len(owned)
    return counts


def memory(pid, proc=Path("/proc")):
    """Memory in KiB. Kernels without AnonHugePages leave the last field empty."""
    keys = {"Rss:", "Pss:", "Private_Clean:", "Private_Dirty:", "Shared_Clean:", "Shared_Dirty:"}
    values = {}
    with (proc / str(pid) / "smaps_rollup").open() as rollup:
        for line in rollup:
            key, *rest = line.split()
            if key in keys or key == "AnonHugePages:":
                if key in values or len(rest) != 2 or rest[1] != "kB" or not rest[0].isdigit():
                    raise RuntimeError(f"invalid smaps_rollup field {key}")
                values[key] = int(rest[0])
    if not keys <= values.keys():
        raise RuntimeError(f"incomplete smaps_rollup for process {pid}")
    private = values["Private_Clean:"] + values["Private_Dirty:"]
    shared = values["Shared_Clean:"] + values["Shared_Dirty:"]
    return values["Rss:"], values["Pss:"], private, shared, values.get("AnonHugePages:", "")
