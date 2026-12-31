"""Unkeyed BLAKE3 vectors for input byte i modulo 251."""
from pathlib import Path
import subprocess
import sys
import tempfile


vectors = {
    0: "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262",
    1: "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213",
    63: "e9bc37a594daad83be9470df7f7b3798297c3d834ce80ba85d6e207627b7db7b",
    64: "4eed7141ea4a5cd4b788606bd23f46e212af9cacebacdc7d1f4c6dc7f2511b98",
    65: "de1e5fa0be70df6d2be8fffd0e99ceaa8eb6e8c93a63f2d8d1c30ecb6b263dee",
    1023: "10108970eeda3eb932baac1428c7a2163b0e924c9a9e25b35bba72b28f70bd11",
    1024: "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7",
    1025: "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444",
    2048: "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a",
    3073: "7124b49501012f81cc7f11ca069ec9226cecb8a2c850cfe644e327d22d3e1cd3",
    8193: "bab6c09cb8ce8cf459261398d2e7aef35700bf488116ceb94a36d0f5f1b7bc3b",
}

cli = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    source = work / "check.lsyn"
    source.write_text("""from std import blake3
@entry
function main(args: List[Text]) -> Result[ExitStatus, ConsoleError]:
    for path in args:
        match files.read_bytes(path):
            case Ok(data):
                val expected = blake3.hash(data)
                var state = blake3.Hasher()
                var pos: UInt[64] = 0
                while pos < data.byte_length():
                    var end = pos + 513
                    if end > data.byte_length():
                        end = data.byte_length()
                    blake3.update(inout state, data[pos:end])
                    pos = end
                blake3.update(inout state, b"")
                assert blake3.finish(state) == expected
                if data.byte_length() >= 1024:
                    var aligned = blake3.Hasher()
                    blake3.update(inout aligned, data[:1024])
                    assert blake3.finish(aligned) == blake3.hash(data[:1024])
                    blake3.update(inout aligned, data[1024:])
                    assert blake3.finish(aligned) == expected
                stdout.write_bytes(expected)?
            case Err(_):
                return Ok(ExitStatus(1))
    return Ok(ExitStatus(0))
""")
    binary = work / "hash"
    subprocess.run([cli, "build", "-O2", source, binary], check=True, timeout=60)
    paths = []
    for size in vectors:
        path = work / str(size)
        path.write_bytes(bytes(i % 251 for i in range(size)))
        paths.append(path)
    for command in [[cli, "start", source], [cli, "start-jit", source], [binary]]:
        cases = paths if command == [binary] else paths[:5]
        output = subprocess.check_output([*command, *cases], timeout=60)
        assert len(output) == len(cases) * 32
        for index, path in enumerate(cases):
            actual = output[index * 32:(index + 1) * 32].hex()
            assert actual == vectors[int(path.name)], (command, path.name, actual)
