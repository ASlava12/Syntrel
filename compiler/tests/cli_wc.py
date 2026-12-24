"""Differential checks against wc -lc and a direct byte oracle."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile


def run(command, status=0, stdout=b"", stderr=b""):
    result = subprocess.run(command, capture_output=True, timeout=30)
    actual = (result.returncode, result.stdout, result.stderr)
    expected = (status, stdout, stderr)
    if actual != expected:
        raise AssertionError(f"{command}: expected {expected!r}, got {actual!r}")


def modes(source, directory, *options):
    binary = directory / "counter"
    run([cli, "build", *options, source, binary])
    return [[cli, command, *options, source] for command in ("start", "start-jit")] + [[binary]]


def check_data(programs, data):
    path.write_bytes(data)
    expected = [data.count(b"\n"), len(data)]
    with path.open("rb") as stream:
        counts = subprocess.check_output(["wc", "-lc"], stdin=stream, timeout=10,
                                         env=dict(os.environ, LC_ALL="C"))
    if list(map(int, counts.split())) != expected:
        raise AssertionError(f"wc disagrees with byte oracle: {counts!r}, {expected}")
    for command in programs:
        run([*command, path], stdout=("%d %d\n" % tuple(expected)).encode())


def check_error(programs, argument, variant):
    message = f"error[E_ENTRY_ERR]: entry returned Err(FileError.{variant})\n".encode()
    for command in programs:
        run([*command, argument], 1, stderr=message)


cli, source = sys.argv[1:3]
with tempfile.TemporaryDirectory() as work:
    directory = Path(work)
    programs = modes(source, directory)
    path = directory / "строки 例.bin"
    check_error(programs, path, "NotFound")
    check_error(programs, directory, "NotRegular")
    for command in programs:
        run([*command, path, path], 2, b"", b"Usage: wc [FILE|-]\n")
    for data in (b"", b"no terminator", b"\n\n\n", b"a\r\nb\rc\nend",
                 "ёлка\n火\u2028🌳".encode(), b"\xff\n\x00\xc3\x80\n\xf0",
                 bytes(range(256)) * 16384):
        check_data(programs, data)
    check_data(programs, data + b"\n")
    # Cross the former aggregate I/O limit. Keep the live payload
    # allowance below two chunks and check the exact EOF boundary.
    data = bytes(range(256)) * 65536 + b"\n"
    check_data(programs, data)
    for command in modes(source, directory, "--file-io-bytes", str(len(data)-1)):
        result = subprocess.run([*command, path], capture_output=True, timeout=30)
        if result.returncode != 1 or result.stdout or not result.stderr.startswith(
                b"error[E_LIMIT]: file I/O byte budget exhausted"):
            raise AssertionError(result)
    larger = modes(source, directory, "--file-io-bytes", str(len(data)),
                   "--blob-bytes", "65536", "--blob-live-bytes", "66000")
    check_data(larger, data)
    check_data(larger, b"x" * 65535 + b"\r\n\n")
    check_data(modes(source, directory, "--blob-bytes", "4096"), b"x"*65535 + b"\n")
    explicit = directory / "explicit.lang"
    explicit.write_text(Path(source).read_text().replace("files.chunks(path)", "files.chunks(path, size = 65536)"))
    check_error(modes(explicit, directory, "--blob-bytes", "65535"), path, "TooLarge")

    # One occurrence of every byte plus two extra 0xff bytes. Avoid
    # decoding raw data, including bytes negative on signed-char hosts.
    path.write_bytes(bytes(range(256)) + b"\xff\xff")
    probe = directory / "probe.lang"
    probe.write_text("""@entry
function main(args: List[Text]) -> Result[ExitStatus, FileError]:
    val raw = files.read_bytes(args[0])?
    val target: UInt[8] = 255
    assert raw.find_any(b"\\xff\\x00") == Some(0 as UInt[64])
    assert raw.find_any(b"\\xff\\x00", 1) == Some(255 as UInt[64])
    assert raw.find_any(b"\\xff", 257) == Some(257 as UInt[64])
    assert raw.skip_any(b"\\x00\\x01\\x00") == 2
    assert raw.skip_any(b"\\x00", 1) == 1
    assert raw.skip_any(b"\\xff", 255) == 258
    assert raw.skip_any(raw) == 258
    assert raw.skip_any(b"", 7) == 7
    assert raw.skip_any(b"", 18446744073709551615) == 258
    assert raw[0:0].skip_any(raw) == 0
    assert raw[1:4].skip_any(b"\\x01\\x02") == 2
    assert raw.find_any(raw, 258) == None
    assert raw.find_any(b"") == None
    assert raw[0:0].find_any(raw) == None
    assert raw.find(b"\\xff\\x00") == None
    assert raw.find(b"\\x00\\x01") == Some(0 as UInt[64])
    assert raw.find(b"\\xff\\xff", 256) == Some(256 as UInt[64])
    assert raw.find(b"\\xff\\xff", 257) == None
    assert raw.find(raw) == Some(0 as UInt[64])
    assert raw.find(b"", 258) == Some(258 as UInt[64])
    assert raw.find(b"", 259) == None
    assert raw.find(b"", 18446744073709551615) == None
    assert raw.count_byte(target) == 3
    assert raw.count_byte(0) == 1
    assert raw.count_byte(128) == 1
    assert raw[0:0].count_byte(0) == 0
    return Ok(ExitStatus(0))
""")
    for command in modes(probe, directory):
        run([*command, path])

    probe.write_text(r"""from std import text

@entry
function main() -> Result[ExitStatus, FileError]:
    assert text.split_once("", "=") == None
    assert text.split_once("abc", "") == None
    assert text.split_once("=", "=") == Some(("", ""))
    assert text.split_once("аб🌳⇒в🌳⇒г", "🌳⇒") == Some(("аб", "в🌳⇒г"))
    assert text.split_once("ababa", "aba") == Some(("", "ba"))
    assert text.split_once("a\0б", "\0") == Some(("a", "б"))
    assert text.split_once("e\u{301}", "é") == None
    return Ok(ExitStatus(0))
""")
    for command in modes(probe, directory):
        run(command)

    # Keep a low descriptor ceiling for the loop, after the compiler has
    # already built the executable. Repeated early returns must close files.
    scope = Path(__file__).parent / "fixtures" / "stream_scope.lang"
    for command in modes(scope, directory):
        path.write_bytes(b"abcd")
        run(["sh", "-c", 'ulimit -n 64 && exec "$@"', "scope", *command, path, directory / "missing"])
        if path.read_bytes() != b"zzzz":
            raise AssertionError("replacement file was not published")

    for mode in ("run", "jit"):
        result = subprocess.run([cli, mode, source, "counts", path], capture_output=True, timeout=10)
        if result.returncode or result.stderr or result.stdout.count(b"FileError.Unavailable") != 1:
            raise AssertionError(result)
    probe.write_text(Path(source).read_text().replace("files.chunks(path)", "files.chunks(path, size = 0)"))
    for command in modes(probe, directory):
        result = subprocess.run([*command, path], capture_output=True, timeout=10)
        if result.returncode != 1 or result.stdout or not result.stderr.startswith(
                b"error[E_ARGUMENT]: file chunk size must be positive"):
            raise AssertionError(result)

    for fault, code in [
        ("    for part in files.chunks(path, 1):\n        break", "E_MUST_USE"),
        ("    effects []\n    for part in files.chunks(path, 1):\n        ignore part", "E_EFFECT"),
        ("    for part in files.chunks(path, true):\n        ignore part", "E_TYPE"),
        ("    for part in stdin.chunks(size = 2, size = 1):\n        ignore part", "E_ARGUMENT"),
        ("    for part in stdin.chunks(timeout_ms = 1, 2):\n        ignore part", "E_ARGUMENT"),
        ("    for part in stdin.text_chunks(timeout_ms = true):\n        ignore part", "E_TYPE"),
        ("    for part in files.text_chunks(path, timeout_ms = 1):\n        ignore part", "E_ARGUMENT"),
        ("    for part in files.chunks():\n        ignore part", "E_ARGUMENT"),
    ]:
        probe.write_text("function invalid(path: Text):\n" + fault + "\n")
        result = subprocess.run([cli, "check", probe], capture_output=True, timeout=10)
        if result.returncode != 1 or code.encode() not in result.stderr:
            raise AssertionError(result)
