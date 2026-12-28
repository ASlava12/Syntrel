"""Loopback only. Exercise the same source through all three execution paths."""
from pathlib import Path
from contextlib import ExitStack
import select
import socket
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).parent / "fixtures/tcp_echo.lsyn"


def exercise(command, tutorial=False):
    server = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert select.select([server.stdout], [], [], 20)[0], command
        line = server.stdout.readline()
        if not line:
            raise AssertionError((command, server.communicate(timeout=5)))
        port = int(line.removeprefix(b"127.0.0.1:") if tutorial else line)
        assert 0 < port <= 65535
        samples = ["Привет!\n".encode()] if tutorial else [bytes(range(256)) * 300, b""]
        for data in samples:
            with socket.create_connection(("127.0.0.1", port), timeout=10) as client:
                client.sendall(data)
                client.shutdown(socket.SHUT_WR)
                reply = bytearray()
                while chunk := client.recv(4096):
                    reply.extend(chunk)
                assert reply == (data if tutorial else data + b"done"), (command, len(reply))
        out, err = server.communicate(timeout=10)
        assert (server.returncode, out, err) == (0, b"", b""), (command, out, err)
    finally:
        if server.poll() is None:
            server.kill()
        server.wait()


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "echo"
    for mode in ("start", "start-jit"):
        exercise([cli, mode, source])
    subprocess.run([cli, "build", source, app], check=True, timeout=60)
    exercise([app])

    tutorial = Path(__file__).resolve().parents[2] / "docs/tutorial/examples/tcp_echo.lsyn"
    for mode in ("start", "start-jit"):
        exercise([cli, mode, tutorial], tutorial=True)
    subprocess.run([cli, "build", tutorial, app], check=True, timeout=60)
    exercise([app], tutorial=True)

    client = tutorial.with_name("tcp_client.lsyn")
    with subprocess.Popen([app], stdout=subprocess.PIPE, stderr=subprocess.PIPE) as echo:
        try:
            assert select.select([echo.stdout], [], [], 10)[0]
            port = echo.stdout.readline().strip().split(b":")[1].decode()
            reply = subprocess.run([cli, "start", client, port], capture_output=True, timeout=15)
            assert reply.returncode == 0 and not reply.stderr, reply
            label, ticks, unit = reply.stdout.split()
            assert label == b"ping:" and int(ticks) >= 0 and unit == b"ns"
            assert echo.wait(timeout=5) == 0
        finally:
            if echo.poll() is None:
                echo.kill()

    tasks = source.with_name("tcp_tasks.lsyn")
    subprocess.run([cli, "build", tasks, app], check=True, timeout=60)
    for cmd in ([cli, "start", tasks], [cli, "start-jit", tasks], [app]):
        # A sibling leaving before synchronize must wake waiters before 30s.
        result = subprocess.run(cmd, capture_output=True, timeout=10)
        assert (result.returncode, result.stdout, result.stderr) == (0, b"", b""), result

    invalid = Path(work) / "invalid.lsyn"
    for diagnostic, code in [
        ("E_VISIBILITY", """function raw():
    ignore net.client_exchange(b"", 0, 0)"""),
        ("E_TASK", """function listen() -> Result[Unit, net.Error]:
    val server = net.serve_local()?
    net.Server.close(take server)
    return Ok(())
function forbidden() -> Result[Unit, net.Error]:
    val pair = with val group = tasks.scope(deterministic = true):
        val first = group.spawn(() => listen())
        val second = group.spawn(() => listen())
        (group.join(first)?, group.join(second)?)
    return Ok(())"""),
        ("E_RESOURCE", """function leak() -> Result[Unit, net.Error]:
    val server = net.listen_local()?
    return Ok(())"""),
        ("E_EFFECT", """function pure() -> Result[net.Listener, net.Error]:
    effects []
    return net.listen_local()"""),
        ("E_VISIBILITY", """function forge() -> net.Connection:
    return net.Connection(1)"""),
        ("E_VISIBILITY", """function raw():
    ignore net.exchange("".encode_utf8(), 0, 0)"""),
    ]:
        invalid.write_text("from std import net\n" + code + "\n")
        result = subprocess.run([cli, "check", invalid], capture_output=True, timeout=15)
        assert result.returncode and diagnostic.encode() in result.stderr, result


def receive(client):
    data = bytearray()
    while chunk := client.recv(65536):
        data.extend(chunk)
    return data


def events(command):
    server = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert select.select([server.stdout], [], [], 20)[0], command
        address = ("127.0.0.1", int(server.stdout.readline()))
        with socket.create_connection(address, timeout=5) as idle, socket.socket() as large:
            large.settimeout(5)
            large.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
            large.connect(address)
            large.sendall(b"w")
            # Leave one reader idle and the other one's write queue full.
            with socket.create_connection(address, timeout=5) as quick:
                quick.sendall(b"r")
                assert quick.recv(1) == b"a"
                quick.sendall(b"s")
                assert quick.recv(1) == b"b" and quick.recv(1) == b"c"
                quick.sendall(b"t")
                assert receive(quick) == b"ready"
            assert receive(large) == b"abc12345" * (1 << 18) + b"suffixend"
            assert idle.recv(1) == b""
        out, err = server.communicate(timeout=5)
        assert (server.returncode, out, err) == (0, b"", b""), (command, out, err)
    finally:
        if server.poll() is None:
            server.kill()
        server.wait()


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "events"
    example = source.with_name("tcp_events.lsyn")
    for mode in ("start", "start-jit"):
        events([cli, mode, example])
    subprocess.run([cli, "build", example, app], check=True, timeout=60)
    events([app])


def check_budget(command, path, limited):
    server = subprocess.Popen([*command, path], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        assert select.select([server.stdout], [], [], 20)[0], command
        line = server.stdout.readline()
        assert line, (command, server.communicate(timeout=5))
        with ExitStack() as stack:
            address = ("127.0.0.1", int(line))
            clients = [stack.enter_context(socket.create_connection(address, timeout=10))
                       for _ in range(8)]
            for client in clients:
                client.sendall(b"x")
            if not limited:
                expected = path.read_bytes()
                for client in clients:
                    assert receive(client) == expected
            out, err = server.communicate(timeout=10)
            if limited:
                assert server.returncode and b"Text/Bytes live payload budget exhausted" in err, (command, out, err)
            else:
                assert (server.returncode, out, err) == (0, b"", b""), (command, out, err)
    finally:
        if server.poll() is None:
            server.kill()
        server.wait()


with tempfile.TemporaryDirectory() as work:
    app = Path(work) / "budget"
    path = Path(work) / "payload"
    path.write_bytes(bytes(range(256)) * 128)
    example = source.with_name("tcp_budget.lsyn")
    for limited, limit in ((False, 512 * 1024), (True, 224 * 1024)):
        options = ["--blob-live-bytes", str(limit)]
        for mode in ("start", "start-jit"):
            check_budget([cli, mode, *options, example], path, limited)
        subprocess.run([cli, "build", *options, example, app], check=True, timeout=60)
        check_budget([app], path, limited)


def background_files():
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        app = root / "file"
        (root / "empty").write_bytes(b"")
        (root / "payload").write_bytes(b"abcd" * 8192)
        (root / "extra").write_bytes(b"x")
        example = source.resolve().with_name("tcp_file.lsyn")
        for options, errors in [(["--file-io-bytes", "32768"], [None, b"file I/O byte budget exhausted"]),
                                (["--file-io-bytes", "32767"], [b"file I/O byte budget exhausted"]),
                                (["--blob-live-bytes", "24000"], [b"Text/Bytes live payload budget exhausted"])]:
            subprocess.run([cli, "build", *options, example, app], check=True, timeout=60)
            for cmd in ([cli, "start", *options, example], [cli, "start-jit", *options, example], [app]):
                for i, error in enumerate(errors):
                    run = subprocess.run([*cmd, *(["extra"] if i else [])], cwd=root,
                                         capture_output=True, timeout=15)
                    if error:
                        assert run.returncode and error in run.stderr, (cmd, run)
                    else:
                        assert (run.returncode, run.stdout, run.stderr) == (0, b"", b""), (cmd, run)


background_files()


def background_append():
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        app = root / "append"
        example = source.resolve().with_name("tcp_append.lsyn")
        options = ["--file-io-bytes", "8"]
        subprocess.run([cli, "build", *options, example, app], check=True, timeout=60)
        for cmd in ([cli, "start", *options, example], [cli, "start-jit", *options, example], [app]):
            for extra in ([], ["extra"]):
                log = root / "log"
                log.unlink(missing_ok=True)
                run = subprocess.run([*cmd, *extra], cwd=root, capture_output=True, timeout=15)
                if extra:
                    assert run.returncode and b"file I/O byte budget exhausted" in run.stderr, run
                else:
                    assert (run.returncode, run.stdout, run.stderr) == (0, b"", b""), run
                assert log.read_bytes() == b"abc\n"


background_append()


def background_replace():
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        app = root / "replace"
        example = source.resolve().with_name("tcp_replace.lsyn")
        # Mismatch consumes three prefix bytes. Then 3+7 and 3+2.
        # Neither the replacement (7) nor final file (9) fits one Bytes (5).
        options = ["--file-io-bytes", "18", "--blob-bytes", "5"]
        subprocess.run([cli, "build", *options, example, app], check=True, timeout=60)
        for cmd in ([cli, "start", *options, example], [cli, "start-jit", *options, example], [app]):
            for extra in ([], ["extra"]):
                log = root / "log"
                log.write_bytes(b"old")
                with log.open("rb") as old:
                    run = subprocess.run([*cmd, *extra], cwd=root, capture_output=True, timeout=15)
                    if extra:
                        assert run.returncode and b"file I/O byte budget exhausted" in run.stderr, run
                    else:
                        assert (run.returncode, run.stdout, run.stderr) == (0, b"", b""), run
                    assert old.read() == b"old" and log.read_bytes() == b"new\nnew!?"


background_replace()


def background_range():
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        app = root / "range"
        example = source.resolve().with_name("tcp_range.lsyn")
        (root / "payload").write_bytes(b"abcd" * 8192)
        options = ["--file-io-bytes", "7", "--blob-bytes", "32"]
        subprocess.run([cli, "build", *options, example, app], check=True, timeout=60)
        for cmd in ([cli, "start", *options, example], [cli, "start-jit", *options, example], [app]):
            for extra in ([], ["extra"]):
                run = subprocess.run([*cmd, *extra], cwd=root, capture_output=True, timeout=15)
                if extra:
                    assert run.returncode and b"file I/O byte budget exhausted" in run.stderr, run
                else:
                    assert (run.returncode, run.stdout, run.stderr) == (0, b"", b""), run


background_range()
