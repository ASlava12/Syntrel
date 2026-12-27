"""Stage a native SDK on macOS (Homebrew) or Linux (Debian packages), or check a staged SDK."""
import argparse
from contextlib import contextmanager
import ctypes
import errno
import gzip
import hashlib
import json
import os
import re
from pathlib import Path
import runpy
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import zlib


def output(*args):
    return subprocess.check_output(args, text=True, timeout=60).strip()


def file_digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def inventory(root):
    entries = {}
    for path in sorted(root.rglob("*")):
        if path.is_symlink():
            raise ValueError(f"unexpected symlink in SDK: {path}")
        if path.is_dir() or path == root / "manifest.json":
            continue
        if not path.is_file():
            raise ValueError(f"unexpected file type: {path}")
        info = path.stat()
        entries[path.relative_to(root).as_posix()] = {
            "bytes": info.st_size, "mode": stat.S_IMODE(info.st_mode), "sha256": file_digest(path)}
    return entries


RELEASE_KEYS = ("sdk_format", "name", "version", "system", "processor", "llvm", "abi",
                "abi_versions", "formats", "runtime", "stdlib", "interface_sha256")


SDK_SUFFIX = {"syntrel": ".lsyn", "new-lang": ".lang"}


def sdk_name(root):
    names = [name for name in SDK_SUFFIX if os.path.lexists(root / "share" / name / "sdk.json")]
    if len(names) != 1:
        raise ValueError("incomplete SDK or ambiguous SDK layout")
    return names[0]


def pilot_source(root):
    name = sdk_name(root)
    return root / "share" / name / "examples" / ("log_summary" + SDK_SUFFIX[name])


def release_info(info):
    if (not isinstance(info, dict) or type(info.get("sdk_format")) is not int
            or info["sdk_format"] != 1 or info.get("name") not in tuple(SDK_SUFFIX)
            or any(key not in info for key in RELEASE_KEYS)):
        raise ValueError("unrecognized SDK release metadata")
    versions = info["abi_versions"]
    formats = info["formats"]
    if (not isinstance(versions, dict)
            or set(versions) != {"native", "process", "component", "bundle_entry", "bundle_info", "bundle_timed"}
            or any(type(value) is not int or value < 1 for value in versions.values())
            or not isinstance(formats, dict) or not isinstance(formats.get("module"), str)
            or any(type(formats.get(key)) is not int or formats[key] < 1 for key in ("package_lock", "registry"))):
        raise ValueError("invalid SDK interface revisions")
    return {key: info[key] for key in RELEASE_KEYS}


def check_release_files(info, files):
    name = info["name"]
    stdlib = f"share/{name}/stdlib/"
    hashes = info["interface_sha256"]
    expected = {name: item["sha256"] for name, item in files.items()
                if name.startswith("include/lang/") or name.startswith(stdlib)}
    if (not isinstance(hashes, dict) or hashes != expected
            or not {"include/lang/native_abi.h", "include/lang/process_abi.h", "include/lang/bundle_abi.h",
                    stdlib + "std/json" + SDK_SUFFIX[name]} <= hashes.keys()):
        raise ValueError("SDK ABI headers or standard modules differ from compiler inputs")


def probe_release(cli, info):
    release = release_info(info)
    report = json.loads(output(cli, "--version", "--json"))
    if (not isinstance(report, dict) or report.get("llvm_runtime") != release["llvm"]
            or json.dumps(report.get("release"), sort_keys=True) != json.dumps(release, sort_keys=True)):
        raise ValueError("compiler and SDK release metadata differ")
    return release


def verify(root, *, with_manifest=False):
    manifest = root / "manifest.json"
    if manifest.is_symlink() or not manifest.is_file():
        raise ValueError(f"missing regular manifest: {manifest}")
    data = manifest.read_bytes()
    saved = json.loads(data)
    if (not isinstance(saved, dict) or type(saved.get("format")) is not int
            or saved["format"] not in (1, 2) or not isinstance(saved.get("files"), dict)):
        raise ValueError("unrecognized SDK manifest")
    expected = saved["files"]
    actual = inventory(root)
    for name in sorted(set(actual) | set(expected)):
        if name not in actual or actual[name] != expected.get(name):
            raise ValueError(f"SDK file missing, modified or unexpected: {name}")
    name = sdk_name(root)
    if not {f"bin/{name}", f"share/{name}/sdk.json", f"lib/{name}/liblang_process_launcher.a"} <= actual.keys():
        raise ValueError("incomplete SDK")
    info = json.loads((root / "share" / name / "sdk.json").read_text())
    if not isinstance(info, dict) or info.get("name") != name:
        raise ValueError("invalid SDK metadata")
    if saved["format"] == 2:
        release = release_info(info)
        if json.dumps(saved.get("release"), sort_keys=True) != json.dumps(release, sort_keys=True):
            raise ValueError("manifest and SDK release metadata differ")
        check_release_files(release, actual)
    elif "sdk_format" in info or "release" in saved:
        raise ValueError("versioned SDK requires manifest format 2")
    print(f"Verified {len(actual)} files, {sum(item['bytes'] for item in actual.values())} bytes")
    return (actual, data) if with_manifest else actual


def archive_sdk(root, destination):
    """Export a verified SDK without inheriting host ownership or timestamps."""
    root = root.resolve(strict=True)
    parent = destination.parent.resolve(strict=True)
    if parent == root or root in parent.parents:
        raise ValueError("archive destination must be outside the SDK")
    if os.path.lexists(destination):
        raise ValueError(f"output already exists: {destination}")
    files, data = verify(root, with_manifest=True)
    prefix = sdk_name(root) + "-sdk/"
    files["manifest.json"] = dict(mode=0o644, bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
    with tempfile.TemporaryDirectory(dir=parent) as tmp:
        staged = Path(tmp) / "sdk.tar.gz"
        with staged.open("wb") as stream, gzip.GzipFile(
                filename="", mode="wb", fileobj=stream, mtime=0, compresslevel=6) as compressed, \
                tarfile.open(fileobj=compressed, mode="w|", format=tarfile.PAX_FORMAT) as tar:
            for name, entry in sorted(files.items()):
                member = tarfile.TarInfo(prefix + name)
                member.mode = entry["mode"]
                member.size = entry["bytes"]
                with (root / name).open("rb") as source:
                    tar.addfile(member, source)
        # Re-read compressed contents before publication, without extracting
        # any paths. A concurrent edit must not produce a mixed release.
        with tarfile.open(staged, "r|gz") as tar:
            for name, entry in sorted(files.items()):
                member = tar.next()
                if (not member or not member.isfile() or member.name != prefix + name
                        or member.mode != entry["mode"] or member.size != entry["bytes"]):
                    raise ValueError(f"incorrect SDK archive member: {name}")
                with tar.extractfile(member) as source:
                    digest = hashlib.sha256()
                    for block in iter(lambda: source.read(1024 * 1024), b""):
                        digest.update(block)
                if digest.hexdigest() != entry["sha256"]:
                    raise ValueError(f"SDK file changed while archiving: {name}")
            if tar.next() is not None:
                raise ValueError("unexpected SDK archive member")
        checksum = file_digest(staged)
        os.link(staged, destination)
        print(f"{checksum}  {destination.name}")


def read_selection(home):
    current = home / "current"
    journal = home / ".syntrel-selection.json"
    # Only import the old journal on first use. Never roll back past a
    # damaged Syntrel journal or change the legacy manager's own files.
    if not os.path.lexists(journal):
        journal = home / ".new-lang-selection.json"
    if not os.path.lexists(journal) and not os.path.lexists(current):
        return None, None
    if journal.is_symlink() or not journal.is_file():
        raise ValueError("unmanaged SDK selection")
    state = json.loads(journal.read_text())
    if not isinstance(state, dict) or state.get("format") != 1:
        raise ValueError("invalid SDK selection")
    for key in ("active", "previous", "proposed"):
        if key in state and key != "proposed" and state[key] is None:
            continue
        entry = state.get(key)
        if not (isinstance(entry, dict) and isinstance(entry.get("path"), str)
                and Path(entry["path"]).is_absolute()
                and isinstance(entry.get("manifest"), str)
                and re.fullmatch("[0-9a-f]{64}", entry["manifest"])):
            raise ValueError("invalid SDK selection entry")
    active, previous, proposed = state["active"], state["previous"], state["proposed"]
    if current.is_symlink():
        target = os.readlink(current)
        if target == proposed["path"]:
            return proposed, active
        if active and target == active["path"]:
            return active, previous
    elif not os.path.lexists(current) and active is None:
        return None, None
    raise ValueError("current does not match SDK selection")


def check_candidate(root, pinned, *, probe=True):
    verify(root)
    digest = hashlib.sha256((root / "manifest.json").read_bytes()).hexdigest()
    if pinned and pinned != {"path": str(root), "manifest": digest}:
        raise ValueError("previously selected SDK has changed")
    if not probe:
        return pinned
    name = sdk_name(root)
    info = json.loads((root / "share" / name / "sdk.json").read_text())
    if not (isinstance(info, dict) and info.get("name") == name
            and info.get("system") == os.uname().sysname
            and isinstance(info.get("architectures"), list)
            and os.uname().machine in info["architectures"] and info.get("llvm")):
        raise ValueError("incompatible SDK metadata or host")
    # Probe only during activation, managed update or rollback.
    cli = root / "bin" / name
    if "sdk_format" in info:
        probe_release(cli, info)
    elif "LLVM runtime: " + str(info["llvm"]) != output(cli, "--version").split("; ")[-1]:
        raise ValueError("SDK LLVM runtime mismatch")
    with tempfile.TemporaryDirectory() as tmp:
        pilot = Path(tmp) / "pilot"
        subprocess.run([cli, "build", pilot_source(root), pilot],
                       cwd=tmp, check=True, timeout=60)
        result = subprocess.check_output([pilot], input=b'{"level":"INFO","message":"example"}\n',
                                         cwd=tmp, timeout=10)
        if json.loads(result) != {"debug": 0, "info": 1, "warn": 0, "error": 0}:
            raise ValueError("SDK pilot failed")
    return {"path": str(root), "manifest": digest}


@contextmanager
def selection_lock(home):
    import fcntl

    fd = os.open(home, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        os.close(fd)


def switch(home, candidate):
    home = home.resolve()
    if candidate is not None:
        candidate = candidate.resolve(strict=True)
        if candidate == home or candidate in home.parents:
            raise ValueError("selection directory must be outside the SDK")
        home.mkdir(parents=True, exist_ok=True)
    with selection_lock(home):
        select_locked(home, candidate)


def select_locked(home, candidate):
    active, previous = read_selection(home)
    if candidate is None:
        if previous is None:
            raise ValueError("no previous SDK")
        candidate = Path(previous["path"]).resolve(strict=True)
        if candidate != Path(previous["path"]):
            raise ValueError("invalid rollback target")
    if active and active["path"] == str(candidate):
        check_candidate(candidate, active, probe=False)
        return
    pinned = previous if previous and previous["path"] == str(candidate) else None
    proposed = check_candidate(candidate, pinned)
    # The link is the commit point. If interrupted after the journal rename,
    # the old link still selects the old pair, including its rollback target.
    state = dict(format=1, active=active, previous=previous, proposed=proposed)
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        journal = Path(tmp) / "selection"
        journal.write_text(json.dumps(state, indent=2) + "\n")
        link = Path(tmp) / "current"
        link.symlink_to(candidate)
        os.replace(journal, home / ".syntrel-selection.json")
        os.replace(link, home / "current")
    print(f"Selected {candidate}")


def managed_kit(folder):
    # A name alone never authorizes removal. Managed installs and updates write this receipt.
    if folder.is_symlink() or not folder.is_dir() or not re.fullmatch("[0-9a-f]{64}", folder.name):
        return None
    receipt = folder / "owner"
    root = folder / "sdk"
    if receipt.is_symlink() or not receipt.is_file() or root.is_symlink() or not root.is_dir():
        return None
    if receipt.read_bytes() != ("syntrel-update 1 " + folder.name + "\n").encode():
        return None
    if set(folder.iterdir()) != {receipt, root}:
        return None
    files = verify(root)
    if file_digest(root / "manifest.json") != folder.name:
        raise ValueError(f"managed SDK manifest changed: {root}")
    return files


def prune_managed(home, store):
    protected = [Path(item["path"]) for item in read_selection(home) if item]
    for folder in store.iterdir():
        if any(folder == path or folder in path.parents for path in protected):
            continue
        try:
            files = managed_kit(folder)
            if files is None:
                continue
            root = folder / "sdk"
            # Never recursively delete an old installation. Untracked files
            # or folders must survive, even when they appeared after validation.
            paths = [root / name for name in files] + [root / "manifest.json"]
            dirs = {parent for path in paths for parent in path.relative_to(root).parents}
            if {p.relative_to(root) for p in root.rglob("*") if p.is_dir()} != dirs - {Path(".")}:
                raise ValueError(f"unexpected directories in {root}")
            for path in paths:
                path.unlink()
            for directory in sorted(dirs, key=lambda x: len(x.parts), reverse=True):
                (root / directory).rmdir()
            (folder / "owner").unlink()
            folder.rmdir()
            print(f"Removed old managed SDK {folder.name}")
        except (ValueError, OSError) as exc:
            print(f"Skipped SDK cleanup: {exc}", file=sys.stderr)


def unpack_sdk(archive, destination, expected_sha256=None):
    """Read the regular files produced by archive_sdk into a new private tree."""
    destination.mkdir()
    with archive.open("rb") as source:
        if expected_sha256 is not None:
            digest = hashlib.sha256()
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
            if digest.hexdigest() != expected_sha256.lower():
                raise ValueError("SDK archive SHA-256 mismatch")
            source.seek(0)
        with gzip.GzipFile(fileobj=source, mode="rb") as stream, tarfile.open(fileobj=stream, mode="r:") as tar:
            prefix = None
            for member in tar:
                parts = member.name.split("/")
                if prefix is None:
                    prefix = parts[0]
                if (len(parts) < 2 or parts[0] != prefix or prefix not in ("syntrel-sdk", "new-lang-sdk")
                        or any(name in ("", ".", "..") for name in parts)
                        or member.type != tarfile.REGTYPE or member.sparse is not None
                        or member.size < 0 or member.mode & ~0o777):
                    raise ValueError(f"unexpected SDK archive member: {member.name}")
                path = destination.joinpath(*parts[1:])
                path.parent.mkdir(parents=True, exist_ok=True)
                # Exclusive creation also rejects aliases on case-insensitive volumes.
                with tar.extractfile(member) as payload, path.open("xb") as out:
                    shutil.copyfileobj(payload, out, length=1024 * 1024)
                    if out.tell() != member.size:
                        raise ValueError(f"short SDK archive member: {member.name}")
                path.chmod(member.mode)
            # tarfile stops at the first end marker. Drain the gzip trailer
            # to check its CRC before any compiler from this archive can run.
            if stream.tell() != tar.offset + tarfile.BLOCKSIZE:
                raise ValueError("missing SDK archive end marker")
            padding = 0
            for chunk in iter(lambda: stream.read(65536), b""):
                if chunk.strip(b"\0"):
                    raise ValueError("unexpected data after SDK archive")
                padding += len(chunk)
            if padding < tarfile.BLOCKSIZE:
                raise ValueError("truncated SDK archive")
    verify(destination)
    if prefix != sdk_name(destination) + "-sdk":
        raise ValueError("archive prefix does not match SDK layout")


def install(home, archive, expected_sha256=None):
    archive = archive.resolve(strict=True)
    if not archive.is_file():
        raise ValueError("expected a local SDK archive")
    if expected_sha256 is not None and not re.fullmatch("[0-9a-fA-F]{64}", expected_sha256):
        raise ValueError("expected a 64-digit SHA-256 digest")
    managed_install(home, lambda staged, _: unpack_sdk(archive, staged, expected_sha256))


def update(home, build, config):
    managed_install(home, lambda staged, reuse: package(build, staged, config, reuse))


def managed_install(home, stage):
    home = home.resolve()
    home.mkdir(parents=True, exist_ok=True)
    with selection_lock(home):
        if any(os.path.lexists(parent / "share" / name / "sdk.json")
               for parent in (home, *home.parents) for name in SDK_SUFFIX):
            raise ValueError("selection directory must be outside the SDK")
        active, previous = read_selection(home)
        reuse = None
        if active:
            reuse = Path(active["path"])
            if reuse.resolve(strict=True) != reuse:
                raise ValueError("invalid active SDK path")
            check_candidate(reuse, active, probe=False)
        store = home / ".syntrel-managed"
        if store.is_symlink():
            raise ValueError("managed SDK directory cannot be a symlink")
        store.mkdir(mode=0o700, exist_ok=True)
        prune_managed(home, store)
        with tempfile.TemporaryDirectory(dir=store) as tmp:
            incoming = Path(tmp) / "incoming"
            incoming.mkdir()
            staged = incoming / "sdk"
            stage(staged, reuse)
            digest = file_digest(staged / "manifest.json")
            if active and active["manifest"] == digest:
                print(f"Already selected {reuse}")
                return
            folder = store / digest
            candidate = folder / "sdk"
            if previous and previous["manifest"] == digest:
                candidate = Path(previous["path"]).resolve(strict=True)
                if str(candidate) != previous["path"]:
                    raise ValueError("invalid rollback target")
            elif os.path.lexists(folder):
                raise ValueError(f"managed SDK destination already exists: {folder}")
            else:
                (incoming / "owner").write_text("syntrel-update 1 " + digest + "\n")
                incoming.rename(folder)
            try:
                select_locked(home, candidate)
            finally:
                # The current symlink decides which pair survived interruption.
                prune_managed(home, store)


def dependencies(path, library):
    lines = output("/usr/bin/otool", "-L", path).splitlines()
    for line in lines[2 if library else 1:]:
        name = line.strip().split(" (compatibility version", 1)[0]
        if not name.startswith(("/usr/lib/", "/System/Library/")):
            yield name


def clone_or_copy(source, destination):
    # The new SDK must remain independent if the older kit is modified or removed.
    clone = getattr(ctypes.CDLL(None, use_errno=True), "clonefile", None)
    if clone is not None:
        clone.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
        clone.restype = ctypes.c_int
        if clone(os.fsencode(source), os.fsencode(destination), 0) == 0:
            return True
        error = ctypes.get_errno()
        if error not in (errno.EXDEV, errno.ENOTSUP, errno.ENOSYS):
            raise OSError(error, os.strerror(error), str(destination))
    shutil.copyfile(source, destination)
    return False


class Relocation:
    record = "share/syntrel/relocation.json"

    def __init__(self, previous):
        self.previous = previous
        self.inputs = {}
        self.old = {}
        self.inventory = {}
        self.reused = self.cloned = 0
        if previous is not None:
            self.inventory = verify(previous)
            if self.record in self.inventory:
                record = json.loads((previous / self.record).read_text())
                if not isinstance(record, dict) or not isinstance(record.get("inputs"), dict):
                    raise ValueError("invalid SDK relocation record")
                if record.get("format") == 1:
                    self.old = record["inputs"]

    def stage(self, source, target, changes):
        name = "libexec/syntrel/" + target.name
        # Include every install_name_tool argument and the relocation recipe version.
        # Do not publish absolute build paths from the original Mach-O commands.
        digest = file_digest(source)
        recipe = hashlib.sha256(json.dumps([digest, changes]).encode()).hexdigest()
        self.inputs[name] = recipe
        if self.old.get(name) != recipe or name not in self.inventory:
            shutil.copyfile(source, target)
            if file_digest(target) != digest:
                raise ValueError(f"source changed while staging: {source}")
            return False
        cloned = clone_or_copy(self.previous / name, target)
        if file_digest(target) != self.inventory[name]["sha256"]:
            raise ValueError(f"reused SDK file changed while staging: {name}")
        self.reused += target.stat().st_size
        if cloned:
            self.cloned += target.stat().st_size
        return True

    def save(self, root):
        (root / self.record).write_text(json.dumps({"format": 1, "inputs": self.inputs},
                                                  sort_keys=True, indent=2) + "\n")
        print(f"Host tools and libraries: {self.reused} bytes reused, {self.cloned} bytes cloned")


def stage_libraries(root, build, reuse=None):
    relocation = Relocation(reuse)
    host = root / "libexec/syntrel"
    licenses = root / "share/syntrel/licenses"
    host.mkdir(parents=True)
    licenses.mkdir()
    program = root / "bin/syntrel"
    pending = [(program, program, False)]
    lld = (build / "compiler/sdk-lld.txt").read_text().strip()
    if lld:
        source = Path(lld).resolve(strict=True)
        pending.append((source, host / "ld64.lld", False))
        shutil.copyfile(source.parent.parent / "LICENSE.TXT", licenses / "lld.txt")
    libraries = {}
    # Rewrite private copies only. Resolve dependencies before editing a file.
    while pending:
        source, target, library = pending.pop()
        changes = []
        if library:
            changes += ["-id", "@loader_path/" + target.name]
        for name in dependencies(source, library):
            if name.startswith("@rpath/"):
                path = source.parent.parent / "lib" / name.removeprefix("@rpath/")
            elif name.startswith("@loader_path/"):
                path = source.parent / name.removeprefix("@loader_path/")
            elif name.startswith("/"):
                path = Path(name)
            else:
                raise ValueError(f"cannot resolve {name} for {source}")
            real = path.resolve(strict=True)
            basename = path.name
            if basename in libraries:
                if libraries[basename] != real:
                    raise ValueError(f"conflicting libraries for {basename}")
            else:
                libraries[basename] = real
                if not basename.startswith("liblld"):
                    license_name = next((notice for prefix, notice in (
                        ("libLLVM.", "LICENSE.TXT"), ("libz3.", "LICENSE.txt"),
                        ("libzstd.", "LICENSE"), ("libedit.", "COPYING"))
                        if basename.startswith(prefix)), None)
                    if not license_name:
                        raise ValueError(f"missing license mapping for {real}")
                    shutil.copyfile(real.parent.parent / license_name, licenses / (basename + ".txt"))
                pending.append((real, host / basename, True))
            changes += ["-change", name, "@loader_path/" + os.path.relpath(host / basename, target.parent)]
        # No rpath is needed when every private load command names its loader.
        lines = output("/usr/bin/otool", "-l", source).splitlines()
        for i, line in enumerate(lines):
            if line.strip() == "cmd LC_RPATH":
                changes += ["-delete_rpath", lines[i+2].strip().removeprefix("path ").split(" (offset", 1)[0]]
        reused = source != target and relocation.stage(source, target, changes)
        target.chmod(0o755)
        if not reused:
            if changes:
                subprocess.run(["/usr/bin/install_name_tool", *changes, target], check=True, timeout=90)
            subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", target], check=True, timeout=90)
        subprocess.run(["/usr/bin/codesign", "--verify", target], check=True, timeout=90)
        for dep in dependencies(target, library):
            if not dep.startswith("@loader_path/") or (target.parent / dep.removeprefix("@loader_path/")).resolve().parent != host:
                raise ValueError(f"unrelocated dependency {dep} in {target}")
    relocation.save(root)


# Keep the loader, glibc and the C++ ABI shared with the host compiler.
LINUX_SYSTEM = {"libc.so.6", "libm.so.6", "libmvec.so.1", "libpthread.so.0",
                "libdl.so.2", "librt.so.1", "libresolv.so.2", "libutil.so.1",
                "libstdc++.so.6", "libgcc_s.so.1"}


def linux_dependencies(program):
    # Only inspect the trusted CLI just built by this project. ldd resolves
    # the whole dependency graph, including LLVM's indirect dependencies.
    result = subprocess.check_output(["ldd", program], text=True, timeout=60,
                                     env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})
    libraries = {}
    for row in result.splitlines():
        line = row.strip()
        if line.startswith(("linux-vdso.", "linux-gate.", "/lib/ld-linux", "/lib64/ld-linux")):
            continue
        match = re.fullmatch(r"([^/\s]+) => (/.*) \(0x[0-9a-fA-F]+\)", line)
        if not match:
            raise ValueError(f"unresolved or unexpected Linux dependency: {line}")
        name, path = match.groups()
        if name in LINUX_SYSTEM:
            continue
        if name in (".", "..") or name in libraries:
            raise ValueError(f"invalid or ambiguous library name: {name}")
        libraries[name] = Path(path).resolve(strict=True)
    return libraries


def stage_linux(root, reuse):
    program = root / "bin/syntrel"
    host = root / "libexec/syntrel"
    licenses = root / "share/syntrel/licenses"
    host.mkdir(parents=True)
    licenses.mkdir()
    relocation = Relocation(reuse)
    packages = {}
    libraries = linux_dependencies(program)
    for name, source in sorted(libraries.items()):
        owner = output("dpkg-query", "-S", source).removesuffix(": " + str(source))
        if not re.fullmatch(r"[a-z0-9][a-z0-9.+-]*(?::[a-z0-9-]+)?", owner):
            raise ValueError(f"expected a single package owner for {source}: {owner}")
        if owner not in packages:
            version = output("dpkg-query", "-W", "-f=${Version}", owner)
            package = owner.split(":")[0]
            notice = Path("/usr/share/doc") / package / "copyright"
            shutil.copyfile(notice, licenses / (package + ".txt"))
            packages[owner] = {"version": version, "libraries": []}
        packages[owner]["libraries"].append(name)
        # A dependency's own RUNPATH overrides the executable's inherited
        # RPATH. Rewrite that path only on the private copy.
        target = host / name
        dynamic = output("readelf", "-d", source)
        rewrite = "(RUNPATH)" in dynamic or "(RPATH)" in dynamic
        changes = ["ELF", "--set-rpath", "$ORIGIN", output("patchelf", "--version")] if rewrite else ["ELF", "unmodified"]
        if not relocation.stage(source, target, changes) and rewrite:
            subprocess.run(["patchelf", "--set-rpath", "$ORIGIN", target], check=True, timeout=60)
    # The SDK target links with an origin-relative DT_RPATH. Check the
    # actual loader result so a stale build cannot fall back to host LLVM.
    if linux_dependencies(program) != {name: host / name for name in libraries}:
        raise ValueError("Linux SDK resolved dependencies outside its private library directory")
    relocation.save(root)
    return {"architectures": [os.uname().machine], "host_packages": packages}


def normalize_archive(path):
    # Darwin ar stores the builder's uid, gid and wall clock even in the index.
    # Preserve member sizes and offsets so the existing symbol table stays valid.
    data = bytearray(path.read_bytes())
    if not data.startswith(b"!<arch>\n"):
        raise ValueError(f"unsupported archive: {path}")
    pos = 8
    while pos < len(data):
        size = data[pos+48:pos+58].strip()
        if data[pos+58:pos+60] != b"`\n" or not size.isdigit():
            raise ValueError(f"invalid archive header: {path}")
        data[pos+16:pos+40] = b"0".ljust(12) + b"0".ljust(6) * 2
        pos += 60 + int(size) + int(size) % 2
    if pos != len(data):
        raise ValueError(f"truncated archive: {path}")
    path.write_bytes(data)


def package(build, destination, config, reuse=None):
    if sys.platform not in ("darwin", "linux"):
        raise ValueError("expected macOS with Homebrew or Linux with dpkg")
    if os.path.lexists(destination):
        raise ValueError(f"output already exists: {destination}")
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        work = Path(tmp).resolve()
        staging = work / "staging"
        subprocess.run(["cmake", "--install", build, "--component", "SDK", "--prefix", staging,
                        "--config", config], check=True, timeout=120)
        if sys.platform == "linux":
            host_info = stage_linux(staging, reuse)
        else:
            stage_libraries(staging, build, reuse)
        for archive in (staging / "lib/syntrel").glob("*.a"):
            normalize_archive(archive)
        for path in staging.rglob("*"):
            if path.is_file() and not path.is_symlink():
                path.chmod(0o755 if path.stat().st_mode & 0o111 else 0o644)
        root = work / "SDK relocation test"
        staging.rename(root)
        smoke = runpy.run_path(str(Path(__file__).parent / "tests/cli_sdk.py"))["smoke"]
        smoke(root, work)
        metadata = root / "share/syntrel/sdk.json"
        info = json.loads(metadata.read_text())
        release = probe_release(root / "bin/syntrel", info)
        info["host_libraries"] = "libexec/syntrel"
        if sys.platform == "linux":
            info.update(host_info)
            if linux_dependencies(root / "bin/syntrel") != {
                    name: root / info["host_libraries"] / name
                    for package in info["host_packages"].values() for name in package["libraries"]}:
                raise ValueError("Linux SDK dependencies changed after relocation")
        else:
            lld = root / info["host_libraries"] / "ld64.lld"
            info["lld"] = output(lld, "--version") if lld.exists() else None
            info["architectures"] = output("/usr/bin/lipo", "-archs", root / "bin/syntrel").split()
            deployment = re.search(r"^\s*minos ([0-9.]+)$", output("/usr/bin/otool", "-l", root / "bin/syntrel"), re.M)
            if deployment:
                info["compiler_deployment_target"] = deployment.group(1)
        metadata.write_text(json.dumps(info, indent=2)+"\n")
        files = inventory(root)
        (root / "manifest.json").write_text(json.dumps({"format": 2, "release": release, "files": files}, indent=2)+"\n")
        (root / "manifest.json").chmod(0o644)
        verify(root)
        if os.path.lexists(destination):
            raise ValueError(f"output already exists: {destination}")
        root.rename(destination)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--config", default="Release")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--reuse", type=Path, metavar="SDK", help="reuse relocated libraries from a trusted SDK")
    mode.add_argument("--install", type=Path, metavar="ARCHIVE", help="install and select a trusted local SDK archive in HOME")
    parser.add_argument("--sha256", help="expected archive digest for --install")
    mode.add_argument("--update", action="store_true", help="package and activate in HOME, retain one rollback SDK")
    mode.add_argument("--activate", type=Path, metavar="HOME", help="test and select a trusted local SDK")
    mode.add_argument("--rollback", action="store_true", help="test and restore the previous SDK in HOME")
    mode.add_argument("--archive", type=Path, metavar="FILE", help="export a verified SDK as a new tar.gz")
    mode.add_argument("--verify", action="store_true", help="compare files against the local manifest only")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        if args.sha256 is not None and args.install is None:
            parser.error("--sha256 requires --install")
        if args.install is not None:
            install(args.directory, args.install, args.sha256)
        elif args.update:
            update(args.directory, args.build.resolve(), args.config)
        elif args.activate:
            switch(args.activate, args.directory)
        elif args.rollback:
            switch(args.directory, None)
        elif args.archive:
            archive_sdk(args.directory, args.archive)
        elif args.verify:
            verify(args.directory)
        else:
            package(args.build.resolve(), args.directory.absolute(), args.config,
                    args.reuse.resolve(strict=True) if args.reuse else None)
    except (OSError, EOFError, zlib.error, ValueError, tarfile.TarError, subprocess.SubprocessError) as err:
        parser.exit(1, f"SDK error: {err}\n")
