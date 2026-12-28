"""Compare the Syntrel SHA-256 implementation with Python's reference digest."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile


cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    source = work / "check.lsyn"
    source.write_text(r'''from std import digest
@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for path in args:
        if case Ok(data) = files.read_bytes(path):
            stdout.write_bytes(digest.sha256(data))?
            stdout.write_line(digest.sha256_hex(data))?
            var state = digest.Sha256()
            var offset = data.byte_length() // 2
            state.update(data[:offset])
            state.update(b"")
            val prefix = state.value()
            assert state.value() == prefix
            stdout.write_bytes(prefix)?
            var step: UInt[64] = 1
            while offset < data.byte_length():
                val end = if step < data.byte_length() - offset:
                    offset + step
                else:
                    data.byte_length()
                state.update(data[offset:end])
                offset = end
                step = step % 131 + 1
            stdout.write_bytes(state.value())?
            stdout.write_line(state.hex())?
        else:
            return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
''')
    sizes = [0, 1, 2, 55, 56, 57, 63, 64, 65, 119, 120, 121, 127, 128, 129, 255, 256, 4097]
    inputs = [b"abc", "Hello, 雪".encode(), *[(bytes(range(256)) * 17)[:n] for n in sizes]]
    binary = work / "sha"
    subprocess.run([cli, "build", "-O2", source, binary], check=True, timeout=30)
    for command in [[cli, "start", source], [cli, "start-jit", source], [binary]]:
        expected = bytearray()
        paths = []
        for i, data in enumerate(inputs + ([b"a" * 1000000] if command == [binary] else [])):
            path = work / f"payload-{i}"
            path.write_bytes(data)
            paths.append(path)
            digest = hashlib.sha256(data)
            expected.extend(digest.digest() + digest.hexdigest().encode() + b"\n")
            expected.extend(hashlib.sha256(data[:len(data)//2]).digest())
            expected.extend(digest.digest() + digest.hexdigest().encode() + b"\n")
        result = subprocess.check_output([*command, *paths], timeout=30)
        assert result == expected, command
