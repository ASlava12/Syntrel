"""Cross-check std.bytes Base64 and the Edge opening response using independent codecs."""
import base64
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
websocket = Path(__file__).resolve().parents[2] / "examples/edge/http/websocket"


def check(work, name, source, args, expected):
    path = work / (name + ".lsyn")
    path.write_text(source)
    binary = work / name
    subprocess.run([cli, "build", "-O2", path, binary], check=True, timeout=30)
    for cmd in [[cli, "start", path], [cli, "start-jit", path], [binary]]:
        actual = subprocess.check_output([*cmd, *args], timeout=30)
        assert actual == expected, cmd


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    paths = []
    output = bytearray()
    for size in [0, 1, 2, 3, 4, 5, 6, 190, 191, 192, 193, 194, 255, 256, 383, 384, 385, 4097]:
        data = (bytes(range(256)) * 17)[:size]
        path = work / f"data-{size}"
        path.write_bytes(data)
        paths.append(path)
        output.extend(base64.b64encode(data) + b"\n")
    check(work, "codec", r'''from std import bytes

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for path in args:
        if case Ok(data) = files.read_bytes(path):
            val encoded = bytes.base64_encode(data)
            assert bytes.base64_decode(encoded) == Some(data)
            stdout.write_bytes(encoded + b"\n")?
        else:
            return Ok(ExitStatus(1))
    for bad in [b"Zg", b"Zg=", b"Zg===", b"Zg==Zg==", b"Zm8=AAAA", b"====", b"=AAA", b"A=AA", b"AA=A", b"AA A", b"AA\nA", b"AA\xffA", b"-_==", b"Zh==", b"Zm9="]:
        assert bytes.base64_decode(bad) == None
    val alphabet = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
    for i in range(0 as UInt[64], 64):
        val digit = alphabet[i:i + 1]
        assert bytes.base64_decode(b"A" + digit + b"==").is_some() == (i % 16 == 0)
        assert bytes.base64_decode(b"AA" + digit + b"=").is_some() == (i % 4 == 0)
    return Ok(ExitStatus(0))
''', paths, output)

    for name in ("offer", "offer_fields", "response"):
        shutil.copy(websocket / (name + ".lsyn"), work)
    keys = [base64.b64encode(bytes((i + j * 31) % 256 for j in range(16))) for i in range(64)]
    guid = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    expected = bytearray()
    for key in keys:
        value = base64.b64encode(hashlib.sha1(key + guid).digest())
        expected.extend(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                        b"Connection: Upgrade\r\nSec-WebSocket-Accept: " + value +
                        b"\r\nSec-WebSocket-Protocol: binary\r\n\r\n")
    check(work, "upgrade", r'''import offer
import response

@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    val head = b"GET / HTTP/1.1\r\nHost: local\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Key:\t"
    val tail = b" \t\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: chat, binary\r\n\r\n"
    for key in args:
        if case Some(Some((req, _))) = offer.scan(head + key.encode_utf8() + tail).ok():
            if case Some(reply) = response.accept(req, [b"binary"]):
                stdout.write_bytes(reply.header)?
            else:
                return Ok(ExitStatus(1))
        else:
            return Ok(ExitStatus(2))
    return Ok(ExitStatus(0))
''', [k.decode("ascii") for k in keys], expected)
