"""Check Edge admission and reuse of all HTTP slots on loopback."""
import argparse
from contextlib import ExitStack, contextmanager
import http.client
import json
import os
from pathlib import Path
import resource
import select
import signal
import socket
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
SLOTS = 4
FD_LIMIT = 32
SITES = [(b"alpha.test", b"Hello, Syntrel"), (b"beta.test", b"Hello, Beta")]


def limit_files():
    _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (FD_LIMIT, hard))


def send(conn, site, partial=False):
    request = b"GET / HTTP/1.1\r\nHost: " + SITES[site][0] + b"\r\n\r\n"
    if partial:
        request += b"GET / HTTP/1.1\r\nHost: " + SITES[1 - site][0] + b"\r\nX-Pending: " + b"x" * 2048
    conn.sendall(request)


def verify(conn, site):
    with http.client.HTTPResponse(conn) as reply:
        reply.begin()
        if reply.status != 200 or reply.read() != SITES[site][1]:
            raise AssertionError((site, reply.status, "unexpected response"))


def clients(stack, addr, generation):
    group = []
    for i in range(SLOTS):
        conn = stack.enter_context(socket.create_connection(addr, timeout=3))
        site = (generation + i) % len(SITES)
        send(conn, site)
        group.append((conn, site))
    return group


def address(proc):
    if not select.select([proc.stdout], [], [], 10)[0]:
        raise TimeoutError("no startup address")
    host, port = proc.stdout.readline().strip().split(b":")
    if host != b"127.0.0.1":
        raise RuntimeError(host)
    return ("127.0.0.1", int(port))


def workers(proc):
    children = subprocess.check_output(["pgrep", "-P", str(proc.pid)], timeout=3)
    pids = sorted(map(int, children.split()))
    if len(pids) != SLOTS or any(os.getpgid(pid) != proc.pid for pid in pids):
        raise AssertionError("unexpected worker group")
    return pids


def exercise(proc, addr, rounds, expire, pids):
    started = time.monotonic()
    samples = []
    idle_s = None

    def sample(step):
        ids = ",".join(map(str, pids))
        rows = subprocess.check_output(["ps", "-o", "pid=,rss=", "-p", ids], timeout=3)
        usage = dict(tuple(map(int, row.split())) for row in rows.splitlines())
        if sorted(usage) != pids:
            raise AssertionError("worker disappeared during sampling")
        sample = dict(round=step, rss_kib=sum(usage.values()), elapsed_s=round(time.monotonic() - started, 3))
        if len(pids) > 1:
            sample["workers_kib"] = [usage[pid] for pid in pids]
        samples.append(sample)
        if rounds > 6000:
            print(json.dumps(sample), file=sys.stderr, flush=True)

    with ExitStack() as current:
        active = clients(current, addr, 0)
        for conn, site in active:
            verify(conn, site)
        sample(0)
        for step in range(1, rounds + 1):
            with ExitStack() as following:
                waiting = clients(following, addr, step)
                # A complete request followed by a partial header exercises
                # per-peer parser state before the client disappears.
                for conn, site in active:
                    send(conn, site, partial=True)
                    verify(conn, site)
                if select.select([c for c, _ in waiting], [], [], 0.02)[0]:
                    raise AssertionError(f"round {step}: queued client admitted before release")
                for i, (conn, _) in enumerate(active):
                    if i % 2:
                        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                    else:
                        conn.shutdown(socket.SHUT_WR)
                for conn, _ in active[::2]:
                    if conn.recv(1) != b"":
                        raise AssertionError("unexpected reply to incomplete request")
                current.close()
                for conn, site in waiting:
                    verify(conn, site)
                active = waiting
                current.enter_context(following.pop_all())
            if step % min(6000, max(1, rounds // 10)) == 0 or step == rounds:
                sample(step)

        if expire:
            with ExitStack() as following:
                waiting = clients(following, addr, rounds + 1)
                idle_start = time.monotonic()
                for conn, _ in active:
                    conn.sendall(b"GET / HTTP/1.1\r\nHost: ")
                    conn.settimeout(8)
                if select.select([c for c, _ in active + waiting], [], [], 4)[0]:
                    raise AssertionError("slot released before idle timeout")
                for conn, _ in active:
                    if conn.recv(1) != b"":
                        raise AssertionError("unexpected data on idle connection")
                for conn, site in waiting:
                    verify(conn, site)
                idle_s = round(time.monotonic() - idle_start, 3)

    # Refill all slots after draining. A single successful probe could
    # otherwise hide a permanently lost slot.
    with ExitStack() as final:
        for conn, site in clients(final, addr, rounds + 2):
            verify(conn, site)
    return dict(rounds=rounds, slots=SLOTS, fd_limit=FD_LIMIT, half_closes=rounds * (SLOTS // 2),
                resets=rounds * (SLOTS // 2), idle_s=idle_s, expired=SLOTS if expire else 0, refilled=SLOTS,
                samples=samples, elapsed_s=round(time.monotonic() - started, 3))


@contextmanager
def server(app, launcher, port=0):
    if launcher:
        cmd = [launcher, app, "sites.json", "--workers", str(SLOTS),
               "--port", str(port), "--max-connections", "1"]
    else:
        cmd = [app, "--http-local", "sites.json", "--max-connections", str(SLOTS)]
    with subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.PIPE, start_new_session=True,
                          preexec_fn=limit_files) as proc:
        try:
            yield proc, address(proc)
        finally:
            if proc.returncode is None:
                proc.terminate()
                try:
                    status = proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    raise
                if status != (0 if launcher else -signal.SIGTERM):
                    raise RuntimeError(f"unexpected server exit {status}")
            if launcher:
                try:
                    os.killpg(proc.pid, 0)
                except ProcessLookupError:
                    pass
                else:
                    os.killpg(proc.pid, signal.SIGKILL)
                    raise AssertionError("worker group survived launcher exit")


def interrupt_group(proc, addr, pids):
    with ExitStack() as stack:
        active = clients(stack, addr, 0)
        for conn, site in active:
            verify(conn, site)
            conn.sendall(b"GET / HTTP/1.1\r\nHost: ")
        waiting = clients(stack, addr, 1)
        if select.select([c for c, _ in waiting], [], [], 0.02)[0]:
            raise AssertionError("queue not blocked before worker exit")
        if workers(proc) != pids:
            raise AssertionError("worker group changed")
        started = time.monotonic()
        os.kill(pids[0], signal.SIGKILL)
        if proc.wait(timeout=5) != 1:
            raise AssertionError("launcher did not report worker failure")
        for conn, _ in active + waiting:
            try:
                if conn.recv(1):
                    raise AssertionError("unexpected response after worker failure")
            except ConnectionResetError:
                pass
        return started


def run(app, rounds, expire, launcher=None):
    with server(app, launcher) as (proc, addr):
        pids = workers(proc) if launcher else [proc.pid]
        result = exercise(proc, addr, rounds, expire, pids)
        if launcher:
            failed_at = interrupt_group(proc, addr, pids)
    if launcher:
        with server(app, launcher, addr[1]) as (replacement, bound), ExitStack() as stack:
            if bound != addr:
                raise AssertionError("replacement changed port")
            workers(replacement)
            for conn, site in clients(stack, bound, 0):
                verify(conn, site)
            recovery_s = round(time.monotonic() - failed_at, 3)
        result.update(workers=SLOTS, failed_workers=1, restarted_slots=SLOTS, recovery_s=recovery_s)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--rounds", type=int, default=6000)
    parser.add_argument("--expire", action="store_true", help="also wait for idle timeouts")
    parser.add_argument("--launcher", type=Path,
                        help="run four workers, stop one and restart the group on the same port")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("rounds must be positive")
    launcher = args.launcher.resolve() if args.launcher else None
    print(json.dumps(run(args.app.resolve(), args.rounds, args.expire, launcher)))
