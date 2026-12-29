"""Build and link a Swift client for all iOS slices. Optionally run on a booted simulator."""
import argparse
from pathlib import Path
import platform
import plistlib
import subprocess
import tempfile


def run(*args):
    return subprocess.check_output(args, text=True, timeout=120)


def verify(package):
    name = package.stem
    info = plistlib.loads((package / "Info.plist").read_bytes())
    slices = {}
    for item in info["AvailableLibraries"]:
        assert item["SupportedPlatform"] == "ios"
        directory = package / item["LibraryIdentifier"]
        framework = directory / item["LibraryPath"]
        simulator = item.get("SupportedPlatformVariant") == "simulator"
        archs = {"arm64", "x86_64"} if simulator else {"arm64"}
        assert set(item["SupportedArchitectures"]) == archs
        binary = framework / name
        assert set(run("lipo", "-archs", binary).split()) == archs
        for arch in archs:
            symbols = run("nm", "-arch", arch, "-gUj", binary).splitlines()
            expected = {"_" + name + "_call", "_" + name + "_limited"}
            if name in ("SamplesCore", "GroupsCore", "StationsCore"):
                for suffix in (("Item", "Item2") if name != "SamplesCore" else ("Item",)):
                    expected.update("_OBJC_" + kind + "_$_SYN" + name + suffix for kind in ("CLASS", "METACLASS"))
            if name in ("StationsCore", "GroupsCore", "SamplesCore", "AppendCore", "RepeatCore", "RowsCore", "MatrixCore", "BatchCore", "WordsCore", "UpdateCore",
                        "PickCore", "InspectCore", "TransferCore", "RequiredCore", "DecodeCore", "MaybeCore", "CheckCore", "LookupCore",
                        "BlobCore", "EchoCore", "TextCore", "FrameCore"):
                expected.update("_OBJC_" + kind + "_$_SYN" + name + "Outcome" for kind in ("CLASS", "METACLASS"))
            assert set(symbols) == expected, symbols
            assert "minos 15.0" in run("otool", "-arch", arch, "-l", binary)
        slices[simulator] = directory
    assert len(slices) == 2
    return slices


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("syntrel")
parser.add_argument("--simulator", help="UDID of a booted iOS simulator")
args = parser.parse_args()
here = Path(__file__).resolve().parent
examples = here.parents[1] / "examples"
fixtures = here / "fixtures/ios"
numbers = fixtures / "numbers.lsyn"
build = [args.syntrel, "build-xcframework"]
with tempfile.TemporaryDirectory(prefix="iOS Syntrel ") as directory:
    work = Path(directory)
    paths = []
    for name, src, entry in [
        ("GroupsCore", numbers, "groups"),
        ("StationsCore", examples / "portable/samples.lsyn", "stations"),
        ("SamplesCore", examples / "portable/samples.lsyn", "samples"),
        ("AppendCore", numbers, "append_row"),
        ("RepeatCore", numbers, "repeat_rows"),
        ("RowsCore", numbers, "rows"),
        ("MatrixCore", examples / "working/indexed_updates.lsyn", "replace_cell"),
        ("BatchCore", numbers, "batch"), ("WordsCore", numbers, "words"),
        ("UpdateCore", examples / "working/access.lsyn", "update"),
        ("InspectCore", examples / "working/text_bytes.lsyn", "inspect"),
        ("PickCore", numbers, "pick"),
        ("TransferCore", numbers, "transfer"),
        ("DecodeCore", examples / "working/text_bytes.lsyn", "decode"),
        ("MaybeCore", numbers, "optional"), ("CheckCore", numbers, "checked"),
        ("LookupCore", numbers, "lookup"),
        ("RequiredCore", numbers, "required"),
        ("EchoCore", numbers, "echo_text"),
        ("TextCore", examples / "working/text_bytes.lsyn", "greet"),
        ("MixedCore", numbers, "mixed"), ("ReadyCore", numbers, "ready"),
        ("MathCore", examples / "working/fixed_add.lsyn", "add"),
        ("FrameCore", examples / "edge/http/websocket/portable.lsyn", "inspect"),
        ("BigCore", numbers, "twice"), ("FloatCore", numbers, "half"),
        ("BlobCore", numbers, "size"), ("DepthCore", numbers, "depth"),
    ]:
        package = work / (name + ".xcframework")
        run(*build, src, entry, package)
        paths.append(verify(package))

    for dest, error in [(package, "E_IO"), (work / "Not-valid.xcframework", "E_ARGUMENT")]:
        result = subprocess.run([*build, numbers, "depth", dest], capture_output=True, timeout=10)
        assert result.returncode and error.encode() in result.stderr, result
    assert verify(package) == paths[-1]
    assert not list(work.glob(".syntrel-link*"))

    ran = False
    for arch, sim in [("arm64", False), ("x86_64", True), ("arm64", True)]:
        sdk = "iphonesimulator" if sim else "iphoneos"
        target = arch + "-apple-ios15.0" + ("-simulator" if sim else "")
        binary = work / target
        flags = []
        for pair in paths:
            flags += ["-F", pair[sim], "-Xlinker", "-rpath", "-Xlinker",
                      "@executable_path/" + str(pair[sim].relative_to(work))]
        run("xcrun", "--sdk", sdk, "swiftc", "-target", target, *flags,
            examples / "portable/ContentView.swift",
            fixtures / "main.swift", "-o", binary)
        if sim and args.simulator and arch == platform.machine():
            result = run("xcrun", "simctl", "spawn", args.simulator, binary)
            assert result.strip().endswith("Int, Bytes, Float OK"), result
            ran = True
            print(result.strip())
    assert ran or not args.simulator, "No native simulator slice ran"
