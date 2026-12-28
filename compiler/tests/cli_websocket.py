"""Loopback HTTP/1.1 + WebSocket, including reload and a bounded echo path."""
from pathlib import Path
import json
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

cli = Path(sys.argv[1]).resolve()
src = Path(__file__).resolve().parents[2] / "examples/edge/src"
origin = b"https://alpha.test"
sites = [dict(host=host, owner=owner, routes=[dict(path="/", body="home"),
                                              dict(path="/chat", body="chat")])
         for host, owner in [("alpha.test", "alice"), ("beta.test", "bob")]]
request = (b"GET /chat HTTP/1.1\r\nHost: ALPHA.test\r\nUpgrade: websocket\r\n"
           b"Connection: Upgrade\r\nOrigin: " + origin +
           b"\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n")
reply = (b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
         b"Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n")


def packet(op, data=b"", masked=True):
    size = len(data)
    length = min(size, 126) if size < 65536 else 127
    head = bytes([op, length | (128 if masked else 0)])
    if length >= 126:
        head += size.to_bytes(2 if length == 126 else 8, "big")
    if not masked:
        return head + data
    key = b"\x37\xfa\x21\x3d"
    return head + key + bytes(b ^ key[i % 4] for i, b in enumerate(data))


def read(peer, n):
    result = bytearray()
    while len(result) < n:
        part = peer.recv(n - len(result))
        assert part, (len(result), n, result[:150])
        result.extend(part)
    return bytes(result)


def connect(addr):
    return socket.create_connection(addr, timeout=7)


def upgrade(peer):
    peer.sendall(request)
    assert read(peer, len(reply)) == reply


def line(server):
    assert select.select([server.stdout], [], [], 15)[0], "no server notification"
    return server.stdout.readline().strip()


def exercise(addr, server, manifest, native):
    for bad in [request.replace(b"ALPHA", b"beta"), request.replace(b"/chat", b"/"),
                request.replace(origin, b"https://other.test"), request.replace(origin, b"null"),
                request.replace(b"Origin: " + origin + b"\r\n", b"")]:
        with connect(addr) as peer:
            peer.sendall(bad)
            assert read(peer, 12) == b"HTTP/1.1 403"
    with connect(addr) as peer:
        # A normal request and an upgrade can share a keep-alive connection.
        peer.sendall(b"GET / HTTP/1.1\r\nHost: alpha.test\r\n\r\n" + request[:21])
        with peer.makefile("rb", buffering=0) as stream:
            assert stream.readline().startswith(b"HTTP/1.1 200")
            while True:
                field = stream.readline()
                assert field
                if field == b"\r\n":
                    break
            assert read(peer, 11) == b"Hello, home"
        peer.sendall(request[21:])
        assert read(peer, len(reply)) == reply
        tree = "🌳".encode()
        message = packet(1, tree[:2]) + packet(137, b"hi") + packet(128, tree[2:])
        peer.sendall(message[:3])
        peer.sendall(message[3:] + packet(130, b"\xff"))
        expected = packet(138, b"hi", False) + packet(129, tree, False) + packet(130, b"\xff", False)
        assert read(peer, len(expected)) == expected
        if native:
            peer.sendall(packet(129, b"x") * 256)
            assert read(peer, 768) == packet(129, b"x", False) * 256
            data = bytes(range(256)) * 256
            peer.sendall(packet(130, data))
            expected = packet(130, data, False)
            assert read(peer, len(expected)) == expected
        peer.sendall(packet(136, b"\x03\xe8"))
        assert read(peer, 4) == b"\x88\x02\x03\xe8" and peer.recv(1) == b""
    with connect(addr) as peer:
        upgrade(peer)
        peer.sendall(b"\x82\xff" + (65537).to_bytes(8, "big") + bytes(4))
        assert read(peer, 4) == b"\x88\x02\x03\xf1" and peer.recv(1) == b""
    if native:
        with connect(addr) as peer:
            upgrade(peer)
            start = time.monotonic()
            assert peer.recv(1) == b""
            assert time.monotonic() - start >= 4
    with connect(addr) as peer:
        upgrade(peer)
        peer.sendall(b"\x81\x00")
        assert read(peer, 4) == b"\x88\x02\x03\xea" and peer.recv(1) == b""
    with connect(addr) as peer:
        upgrade(peer)
        candidate = manifest.with_suffix(".next")
        candidate.write_text(json.dumps([dict(sites[0], owner="bob"), sites[1]]))
        candidate.replace(manifest)
        assert line(server) == b"reloaded"
        peer.sendall(packet(129, b"hi"))
        assert read(peer, 4) == b"\x88\x02\x03\xf0"
        peer.sendall(packet(136, b"\x03\xf0"))
        assert peer.recv(1) == b""
    with connect(addr) as peer:
        peer.sendall(request)
        assert read(peer, 12) == b"HTTP/1.1 403"


def commands(addr, server, manifest, native):
    close = packet(136, b"\x03\xe8bye", False)
    quit_message = packet(129, b"/quit")
    pong = packet(138, b"ok", False)
    with connect(addr) as peer:
        upgrade(peer)
        # Skipped input must not strand the next complete frame.
        peer.sendall(packet(130, b"\x00\xff") + packet(1, b"ab") + packet(128, b"c"))
        expected = packet(129, b"Hello, abc", False)
        assert read(peer, len(expected)) == expected
        peer.sendall(quit_message + packet(129, b"ignored") + packet(137, b"ok"))
        assert read(peer, len(close + pong)) == close + pong
        peer.sendall(packet(136, b"\x03\xe8"))
        assert peer.recv(1) == b""
    with connect(addr) as peer:
        upgrade(peer)
        peer.sendall(quit_message + packet(136))
        assert read(peer, len(close)) == close and peer.recv(1) == b""
    if native:
        # A reply that exceeds the limit must never enter the send queue.
        with connect(addr) as peer:
            upgrade(peer)
            peer.sendall(packet(129, b"x" * 65536))
            assert read(peer, 4) == packet(136, b"\x03\xf3", False)
            peer.sendall(packet(136))
            assert peer.recv(1) == b""
        with connect(addr) as peer:
            upgrade(peer)
            peer.sendall(quit_message)
            assert read(peer, len(close)) == close
            start = time.monotonic()
            # A Pong after three seconds must not reset the five-second timer.
            time.sleep(3)
            peer.sendall(packet(137, b"ok"))
            assert read(peer, len(pong)) == pong
            assert peer.recv(1) == b""
            assert 4 <= time.monotonic() - start < 7


def coap(addr, server, manifest, native):
    negotiation = b"Sec-WebSocket-Protocol: coap\r\n\r\n"
    csm = b"\x00\xe1"

    def begin(peer):
        peer.sendall(request[:-2] + negotiation)
        expected = reply[:-2] + negotiation + packet(130, csm, False)
        assert read(peer, len(expected)) == expected

    def exchange(peer, wire, expected):
        peer.sendall(wire)
        got = read(peer, len(expected))
        assert got == expected, (got, expected)

    with connect(addr) as peer:
        begin(peer)
        exchange(peer, packet(130, csm + b"\x22\x04\x80\x20") +
                 packet(2, b"\x02\xe2a") + packet(137, b"!") + packet(128, b"b\x20"),
                 packet(138, b"!", False) + packet(130, b"\x02\xe3ab", False))
        for query, answer in [(b"\x02\x01xy", b"\x02\x45xy\xc0\xffready"),
                              (b"\x00\x01\xb1x", b"\x00\x84"),
                              (b"\x00\x01\x10", b"\x00\x82"),
                              (b"\x00\x02", b"\x00\x85"),
                              (b"\x00\xe2\xed\x00\x01\x00" + bytes(13), b"\x00\xe3")]:
            exchange(peer, packet(130, query), packet(130, answer, False))

        path = b"\xb5value"
        get = b"\x01\x01a" + path
        put = b"\x01\x03b" + path
        content = b"\x01\x45a\xc1\x2a"
        data = b"\xffx\x00\xff"
        for query, answer in [(get, content),
                              (put + b"\x11\x2a\xff" + data, b"\x01\x44b"),
                              (put + b"\x11\xff\xffbad", b"\x01\x8fb"),
                              (get, content + b"\xff" + data),
                              (b"\x00\x01\x3aALPHA.test", b"\x00\x45\xc0\xffready"),
                              (b"\x00\x03\x39beta.test\x85value\xffbad", b"\x00\x84"),
                              (b"\x00\x01\x3aalpha.test\x0aalpha.test", b"\x00\x82"),
                              (get + b"\x61\x2a", content + b"\xff" + data),
                              (get + b"\x62\x00\x2a", content + b"\xff" + data),
                              (get + b"\x60", b"\x01\x86a"),
                              (get + b"\x60\x00", b"\x01\x82a"),
                              (get + b"\x63\x00\x00\x2a", b"\x01\x82a"),
                              (b"\x00\x01\xd0\x04", b"\x00\x45\xc0\xffready"),
                              (b"\x00\x01\xd1\x04\x2a", b"\x00\x86"),
                              (b"\x00\x01\xb1x\x60", b"\x00\x84"),
                              (get + b"\x01x", b"\x01\x84a")]:
            exchange(peer, packet(130, query), packet(130, answer, False))
        with connect(addr) as other:
            begin(other)
            exchange(other, packet(130, csm) + packet(130, get), packet(130, content, False))
        exchange(peer, packet(130, put) + packet(130, get),
                 packet(130, b"\x01\x44b", False) + packet(130, content, False))

    for wire, code in [(packet(130, b"\x00\x01"), 1002),
                       (packet(130, b"\x09\xe1" + bytes(9)), 1002),
                       (packet(130, csm) + packet(130, put + b"\xff"), 1002),
                       (packet(130, csm + b"\xd0"), 1002),
                       (packet(130, csm + b"\x0f"), 1002),
                       (packet(130, csm) + packet(130, b"\x00\xe4"), 1000), (packet(129, b"text"), 1003),
                       (packet(130, b"\x02\xe1a"), 1002), (packet(130, b"\x10\xe1"), 1002),
                       (packet(130, csm + b"\x10"), 1002), (packet(130, csm + b"\x22x"), 1002),
                       (packet(130, csm + bytes(1151)), 1009),
                       (packet(130, csm + b"\x21\x04") + packet(130, csm) +
                        packet(130, b"\x00\x01"), 1009)]:
        with connect(addr) as peer:
            begin(peer)
            exchange(peer, wire, packet(136, code.to_bytes(2, "big"), False))
    with connect(addr) as peer:
        begin(peer)
        exchange(peer, packet(130, csm) + packet(130, b"\x00\x01"),
                 packet(130, b"\x00\x45\xc0\xffready", False))


def protocols(addr, server, manifest, native):
    def opening(*lines):
        return request[:-2] + b"".join(b"Sec-WebSocket-Protocol: " + name + b"\r\n"
                                       for name in lines) + b"\r\n"

    def agree(peer, chosen, *lines):
        peer.sendall(opening(*lines))
        expected = reply[:-2] + b"Sec-WebSocket-Protocol: " + chosen + b"\r\n\r\n"
        assert read(peer, len(expected)) == expected

    def expect(peer, text):
        expected = packet(129, text, False)
        assert read(peer, len(expected)) == expected

    for choices in [(), (b"other",), (b"COUNT.v1",), (b"count.v1", b"count.v1")]:
        with connect(addr) as peer:
            peer.sendall(opening(*choices))
            assert read(peer, 12) == b"HTTP/1.1 403"

    with connect(addr) as a, connect(addr) as b, connect(addr) as c:
        agree(a, b"count.v1", b"other, count.v1", b"bytes.v1")
        agree(b, b"bytes.v1", b"bytes.v1, count.v1")
        agree(c, b"count.v1", b"count.v1")
        a.sendall(packet(129, b"one") + packet(130, b"two"))
        expect(a, b"message 1")
        expect(a, b"message 2")
        c.sendall(packet(129))
        expect(c, b"message 1")
        tree = "🌳".encode()
        b.sendall(packet(1, tree[:2]) + packet(137, b"!") + packet(128, tree[2:]))
        assert read(b, 3) == packet(138, b"!", False)
        expect(b, b"bytes 4")
        b.sendall(packet(130, b"\x00\xff"))
        expect(b, b"bytes 6")
        # A new snapshot with the same grant preserves the live session.
        candidate = manifest.with_suffix(".next")
        candidate.write_text(json.dumps(sites, indent=2))
        candidate.replace(manifest)
        assert line(server) == b"reloaded"
        a.sendall(packet(129, b"after reload"))
        expect(a, b"message 3")
        c.sendall(packet(129, b"still separate"))
        expect(c, b"message 2")
        for peer in (a, b, c):
            peer.sendall(packet(136))
            assert read(peer, 2) == b"\x88\x00" and peer.recv(1) == b""

    with connect(addr) as peer:
        agree(peer, b"count.v1", b"count.v1")
        peer.sendall(packet(129, b"again"))
        expect(peer, b"message 1")


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    # Verify the effect boundary of the actual Handler alias.
    modules = work / "websocket"
    shutil.copytree(src.parent / "http/websocket", modules)
    bad = modules / "bad.lsyn"
    bad.write_text('''from ws import Message, Action, Handler
function noisy(message: Message) -> Action:
    ignore stdout.write_line("event")
    return Action.Send(message)
val handler: Handler = noisy
ignore handler
''')
    result = subprocess.run([cli, "check", bad], capture_output=True, timeout=15)
    assert result.returncode == 1 and b"E_EFFECT" in result.stderr, result
    bad.write_text('''from ws import Message, Action, Stateful
function noisy(inout count: UInt[64], message: Message) -> Action:
    count += 1
    ignore stdout.write_line("event")
    return Action.Send(message)
val handler: Stateful[UInt[64]] = noisy
ignore handler
''')
    result = subprocess.run([cli, "check", bad], capture_output=True, timeout=15)
    assert result.returncode == 1 and b"E_EFFECT" in result.stderr, result
    app = work / "ws"
    manifest = work / "sites.json"
    for entry, run in [("ws_coap.lsyn", coap), ("ws_protocols.lsyn", protocols), ("ws_local.lsyn", exercise),
                       ("ws_commands.lsyn", commands)]:
        program = ["--package", src / "package.nlpkg", src / entry]
        subprocess.run([cli, "build", *program[:2], "-O2", program[2], app], check=True, timeout=60)
        for invalid in ("null", "https://alpha.test/path", "https://alice@alpha.test", "*"):
            rejected = subprocess.run([app, manifest, "alpha.test", "/chat", invalid, "alice"], timeout=5)
            assert rejected.returncode == 64
        for command in [[app], [cli, "start", *program], [cli, "start-jit", *program]]:
            manifest.write_text(json.dumps(sites))
            with subprocess.Popen([*command, manifest, "alpha.test", "/chat", origin.decode(), "alice"],
                                  stdout=subprocess.PIPE) as server:
                try:
                    host, port = line(server).split(b":")
                    assert host == b"127.0.0.1"
                    run(("127.0.0.1", int(port)), server, manifest, command == [app])
                finally:
                    server.terminate()
