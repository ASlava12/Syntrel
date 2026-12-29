"""Build Android libraries and optionally run the Java client on a chosen emulator."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
ABIS = {"arm64-v8a": (2, 183), "armeabi-v7a": (1, 40), "x86": (1, 3), "x86_64": (2, 62)}


def run(*args):
    return subprocess.check_output(args, text=True, timeout=120)


def verify(data, abi, name):
    bits, machine = ABIS[abi]
    assert data[:6] == b"\x7fELF" + bytes([bits, 1])
    assert struct.unpack_from("<HH", data, 16) == (3, machine)
    assert b"libc++_shared.so" not in data
    for method in ("call", "limited"):
        assert ("Java_org_syntrel_" + name.replace("_", "_1") + "_" + method + "\0").encode() in data
    wide = bits == 2
    offset = struct.unpack_from("<Q" if wide else "<I", data, 32 if wide else 28)[0]
    size, count = struct.unpack_from("<HH", data, 54 if wide else 42)
    loads = []
    for pos in range(offset, offset + count * size, size):
        if struct.unpack_from("<I", data, pos)[0] == 1:
            loads.append(struct.unpack_from("<Q" if wide else "<I", data, pos + (48 if wide else 28))[0])
    assert loads and min(loads) >= 16384


def execute(serial, work, jars):
    assert re.fullmatch(r"emulator-[0-9]+", serial)
    adb = ["adb", "-s", serial]
    abi = run(*adb, "shell", "getprop", "ro.product.cpu.abi").strip()
    assert abi in ABIS
    run("d8", "--min-api", "24", "--output", work, work / "Check.class", *jars)
    remote = run(*adb, "shell", "mktemp -d /data/local/tmp/syntrel.XXXXXX").strip()
    if not re.fullmatch(r"/data/local/tmp/syntrel\.[a-zA-Z0-9]+", remote):
        raise ValueError(remote)
    try:
        run(*adb, "push", work / "classes.dex", *(work / "jni" / abi).glob("*.so"), remote + "/")
        result = run(*adb, "shell", f"cd {remote} && chmod 444 classes.dex && "
                     f"dalvikvm -Xcheck:jni -Djava.library.path={remote} -cp {remote}/classes.dex Check")
        assert "Android JNI OK" in result, result
        print(result.strip())
    finally:
        run(*adb, "shell", "rm", "-rf", remote)


parser = argparse.ArgumentParser()
parser.add_argument("cli", type=Path)
parser.add_argument("--emulator")
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix="Syntrel AAR ") as temp:
    work = Path(temp)
    jars = []
    for name, path, entry in [
        ("GroupsCore", "compiler/tests/fixtures/ios/numbers.lsyn", "groups"),
        ("StationsCore", "examples/portable/samples.lsyn", "stations"),
        ("SamplesCore", "examples/portable/samples.lsyn", "samples"),
        ("AppendCore", "compiler/tests/fixtures/ios/numbers.lsyn", "append_row"),
        ("RepeatCore", "compiler/tests/fixtures/ios/numbers.lsyn", "repeat_rows"),
        ("RowsCore", "compiler/tests/fixtures/ios/numbers.lsyn", "rows"),
        ("MatrixCore", "examples/working/indexed_updates.lsyn", "replace_cell"),
        ("BatchCore", "compiler/tests/fixtures/ios/numbers.lsyn", "batch"),
        ("WordsCore", "compiler/tests/fixtures/ios/numbers.lsyn", "words"),
        ("UpdateCore", "examples/working/access.lsyn", "update"),
        ("InspectCore", "examples/working/text_bytes.lsyn", "inspect"),
        ("PickCore", "compiler/tests/fixtures/ios/numbers.lsyn", "pick"),
        ("TransferCore", "compiler/tests/fixtures/ios/numbers.lsyn", "transfer"),
        ("RequiredCore", "compiler/tests/fixtures/ios/numbers.lsyn", "required"),
        ("DecodeCore", "examples/working/text_bytes.lsyn", "decode"),
        ("MaybeCore", "compiler/tests/fixtures/ios/numbers.lsyn", "optional"),
        ("CheckCore", "compiler/tests/fixtures/ios/numbers.lsyn", "checked"),
        ("LookupCore", "compiler/tests/fixtures/ios/numbers.lsyn", "lookup"),
        ("EchoCore", "compiler/tests/fixtures/ios/numbers.lsyn", "echo_text"),
        ("TextCore", "examples/working/text_bytes.lsyn", "greet"),
        ("BlobCore", "compiler/tests/fixtures/ios/numbers.lsyn", "size"),
        ("MathCore", "examples/working/fixed_add.lsyn", "add"),
        ("WordCore", "compiler/tests/fixtures/ios/numbers.lsyn", "identity"),
        ("MixedCore", "compiler/tests/fixtures/ios/numbers.lsyn", "mixed"),
        ("ReadyCore", "compiler/tests/fixtures/ios/numbers.lsyn", "ready"),
        ("FloatCore", "compiler/tests/fixtures/ios/numbers.lsyn", "half"),
        ("Depth_Core", "compiler/tests/fixtures/ios/numbers.lsyn", "depth"),
        ("FrameCore", "examples/edge/http/websocket/portable.lsyn", "inspect"),
    ]:
        archive = work / (name + ".aar")
        run(args.cli.resolve(), "build-aar", ROOT / path, entry, archive)
        with zipfile.ZipFile(archive) as aar:
            manifest = aar.read("AndroidManifest.xml")
            assert f'package="org.syntrel.generated.{name}"'.encode() in manifest
            assert b'android:minSdkVersion="24"' in manifest
            assert ("-keep class org.syntrel." + name + " ").encode() in aar.read("proguard.txt")
            jar = work / (name + ".jar")
            jar.write_bytes(aar.read("classes.jar"))
            jars.append(jar)
            for abi in ABIS:
                library = f"jni/{abi}/libsyntrel_{name}.so"
                verify(aar.read(library), abi, name)
                aar.extract(library, work)
    run("javac", "-encoding", "UTF-8", "--release", "8", "-Xlint:-options", "-proc:none", "-cp", str(work / "*"),
        "-d", work, ROOT / "compiler/tests/fixtures/android/Check.java")
    if args.emulator:
        execute(args.emulator, work, jars)
