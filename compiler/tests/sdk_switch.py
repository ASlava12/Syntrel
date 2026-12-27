"""Check SDK archive normalization and interrupted local updates on macOS and Linux."""
import errno
import json
import os
from pathlib import Path
import runpy
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sdk = runpy.run_path(str(Path(__file__).parents[1] / "package-sdk.py"))
switch = sdk["switch"]


def seal(root):
    (root / "manifest.json").write_text(json.dumps({"format": 1, "files": sdk["inventory"](root)}))


def kit(root):
    for subdir in ("bin", "share/syntrel", "lib/syntrel"):
        (root / subdir).mkdir(parents=True)
    (root / "lib/syntrel/liblang_process_launcher.a").write_bytes(b"fixture")
    (root / "share/syntrel/sdk.json").write_text(json.dumps(dict(
        name="syntrel", system=os.uname().sysname, architectures=[os.uname().machine], llvm="23")))
    cli = root / "bin/syntrel"
    cli.write_text("""#!/bin/sh
if [ "$1" = --version ]; then
    echo 'LLVM runtime: 23'
    exit
fi
cat > "$3" <<'END'
#!/bin/sh
echo '{"debug":0,"info":1,"warn":0,"error":0}'
END
chmod +x "$3"
""")
    cli.chmod(0o755)
    seal(root)
    return root


class TestSDK(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name).resolve()
        self.home = self.root / "SDK home"
        self.current = self.home / "current"
        self.a, self.b = kit(self.root / "A"), kit(self.root / "B")

    def update(self, tag):
        def stage(build, dest, config, reuse):
            root = kit(dest)
            (root / "version").write_text(tag)
            seal(root)
        with patch.dict(sdk["update"].__globals__, package=stage):
            sdk["update"](self.home, self.root, "Release")
        return self.current.resolve()

    def test_retention(self):
        switch(self.home, self.a)
        one = self.update("one")
        two = self.update("two")
        self.assertEqual(self.update("two"), two)
        self.assertTrue(one.is_dir())
        self.assertTrue(self.a.is_dir())
        three = self.update("three")
        self.assertFalse(one.exists())
        self.assertEqual(len(list(three.parent.parent.iterdir())), 2)
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), two)
        self.assertEqual(self.update("three"), three)
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), two)

    def test_update_failure(self):
        one = self.update("one")
        two = self.update("two")
        replace = os.replace

        def fail(src, dst):
            if dst == self.current:
                raise OSError("interrupted")
            replace(src, dst)

        with patch.object(os, "replace", fail), self.assertRaisesRegex(OSError, "interrupted"):
            self.update("three")
        self.assertEqual(self.current.resolve(), two)
        self.assertEqual(len(list(two.parent.parent.iterdir())), 2)
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), one)

    def test_preserve_foreign_files(self):
        first = self.update("one")
        store = first.parent.parent
        symlink = store / ("a" * 64)
        symlink.symlink_to(self.a)
        untracked = kit(store / ("b" * 64) / "sdk")
        second = self.update("two")
        (first / "notes").write_text("mine")
        self.update("three")
        (second / "empty").mkdir()
        self.update("four")
        self.assertEqual((first / "notes").read_text(), "mine")
        self.assertTrue((first / "bin/syntrel").is_file())
        self.assertTrue((second / "empty").is_dir())
        self.assertTrue((second / "bin/syntrel").is_file())
        self.assertTrue((untracked / "bin/syntrel").is_file())
        self.assertTrue(symlink.is_symlink())
        self.assertTrue((self.a / "bin/syntrel").is_file())

    def test_preserve_modified_active(self):
        first = self.update("one")
        (first / "notes").write_text("mine")
        with self.assertRaisesRegex(ValueError, "unexpected"):
            self.update("two")
        self.assertEqual(self.current.resolve(), first)
        self.assertEqual((first / "notes").read_text(), "mine")

    def test_update_inside_sdk(self):
        with self.assertRaisesRegex(ValueError, "outside"):
            sdk["update"](self.a, self.root, "Release")
        self.assertFalse((self.a / ".syntrel-managed").exists())

    def test_store_symlink(self):
        self.home.mkdir()
        (self.home / ".syntrel-managed").symlink_to(self.a)
        with self.assertRaisesRegex(ValueError, "symlink"):
            self.update("one")
        self.assertFalse(self.current.exists())

    def test_interruption(self):
        replace = os.replace

        def fail(src, dst):
            if dst == self.current:
                raise OSError("interrupted")
            replace(src, dst)

        for candidate in (self.a, self.b, kit(self.root / "C")):
            before = sdk["read_selection"](self.home)
            with patch.object(os, "replace", fail), self.assertRaisesRegex(OSError, "interrupted"):
                switch(self.home, candidate)
            self.assertEqual(sdk["read_selection"](self.home), before)
            if candidate in (self.a, self.b):
                switch(self.home, candidate)
        switch(self.home, self.b)
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), self.a)
        self.assertEqual(len(list(self.home.iterdir())), 2)

    def test_pinning(self):
        switch(self.home, self.a)
        with self.assertRaisesRegex(ValueError, "no previous"):
            switch(self.home, None)
        switch(self.home, self.b)
        (self.a / "unexpected").touch()
        with self.assertRaisesRegex(ValueError, "unexpected"):
            switch(self.home, None)
        seal(self.a)
        with self.assertRaisesRegex(ValueError, "changed"):
            switch(self.home, None)
        self.assertEqual(self.current.resolve(), self.b)

    def test_failed_probe(self):
        switch(self.home, self.a)
        (self.b / "bin/syntrel").write_text("#!/bin/sh\necho wrong\n")
        seal(self.b)
        with self.assertRaisesRegex(ValueError, "mismatch"):
            switch(self.home, self.b)
        self.assertEqual(self.current.resolve(), self.a)

    def test_bad_pilot_and_missing_active(self):
        switch(self.home, self.a)
        cli = self.b / "bin/syntrel"
        original = cli.read_text()
        cli.write_text(original.replace('"info":1', '"info":0'))
        seal(self.b)
        with self.assertRaisesRegex(ValueError, "pilot failed"):
            switch(self.home, self.b)
        self.assertEqual(self.current.resolve(), self.a)
        cli.write_text(original)
        seal(self.b)
        switch(self.home, self.b)
        self.b.rename(self.root / "offline")
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), self.a)

    def test_missing_manifest_entry(self):
        path = self.a / "manifest.json"
        manifest = json.loads(path.read_text())
        manifest["files"]["missing"] = None
        path.write_text(json.dumps(manifest))
        with self.assertRaisesRegex(ValueError, "missing"):
            switch(self.home, self.a)
        self.assertFalse(self.current.is_symlink())

    def test_unmanaged(self):
        self.home.mkdir()
        self.current.symlink_to(self.a)
        with self.assertRaisesRegex(ValueError, "unmanaged"):
            switch(self.home, self.b)
        self.assertEqual(self.current.resolve(), self.a)
        with self.assertRaisesRegex(ValueError, "outside"):
            switch(self.b / "state", self.b)

    def test_relocation(self):
        reuse = sdk["Relocation"]
        original = self.root / "source"
        original.write_bytes(b"input")
        old = self.a / "libexec/syntrel/library"
        old.parent.mkdir(parents=True)
        args = ["-change", "/private/build/input", "@loader_path/input"]
        first = reuse(None)
        self.assertFalse(first.stage(original, old, args))
        old.write_bytes(b"relocated")
        first.save(self.a)
        self.assertNotIn("/private/build", (self.a / first.record).read_text())
        seal(self.a)

        second = reuse(self.a)
        new = self.b / "libexec/syntrel/library"
        new.parent.mkdir(parents=True)
        self.assertTrue(second.stage(original, new, args))
        self.assertEqual(second.reused, len(b"relocated"))
        self.assertEqual(new.read_bytes(), old.read_bytes())
        self.assertFalse(new.samefile(old))
        new.write_bytes(b"edited")
        self.assertEqual(old.read_bytes(), b"relocated")
        new.unlink()
        self.assertFalse(second.stage(original, new, args + ["changed"]))
        self.assertEqual(new.read_bytes(), b"input")
        new.unlink()
        original.write_bytes(b"other")
        self.assertFalse(second.stage(original, new, args))
        self.assertEqual(new.read_bytes(), b"other")
        new.unlink()
        original.write_bytes(b"input")
        old.write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "changed while staging"):
            second.stage(original, new, args)
        with self.assertRaisesRegex(ValueError, "modified"):
            reuse(self.a)

    def test_clone_failure(self):
        source = self.root / "lib"
        source.write_bytes(b"contents")
        target = self.root / "copy"
        with patch("ctypes.CDLL") as libc:
            libc.return_value.clonefile.return_value = -1
            with patch("ctypes.get_errno", return_value=errno.EXDEV):
                self.assertFalse(sdk["clone_or_copy"](source, target))
            self.assertEqual(target.read_bytes(), source.read_bytes())
            target.unlink()
            with patch("ctypes.get_errno", return_value=errno.ENOSPC):
                with self.assertRaises(OSError) as exc:
                    sdk["clone_or_copy"](source, target)
                self.assertEqual(exc.exception.errno, errno.ENOSPC)
            self.assertFalse(target.exists())

    def test_elf_dependencies(self):
        library = self.root / "host libs" / "libLLVM.so.23.1"
        library.parent.mkdir()
        library.write_bytes(b"fixture")
        deps = sdk["linux_dependencies"]
        for loader in ("/lib/ld-linux-aarch64.so.1", "/lib64/ld-linux-x86-64.so.2"):
            listing = f"""linux-vdso.so.1 (0x1234)
    libLLVM.so.23.1 => {library} (0x1234)
    libstdc++.so.6 => /usr/lib/libstdc++.so.6 (0x01)
    libc.so.6 => /usr/lib/libc.so.6 (0x02)
    {loader} (0x03)
"""
            with patch("subprocess.check_output", return_value=listing):
                self.assertEqual(deps("compiler"), {library.name: library})
        for row in ("libx.so => not found", "/build/libLLVM.so (0x01)",
                    f"../lib.so => {library} (0x01)", f".. => {library} (0x01)",
                    f"lib.so => {library} (0x01)\nlib.so => {library} (0x02)"):
            with patch("subprocess.check_output", return_value=row):
                with self.assertRaises(ValueError):
                    deps("compiler")

    def legacy_kit(self):
        for folder in ("bin", "share", "lib"):
            (self.a / folder / "syntrel").rename(self.a / folder / "new-lang")
        metadata = self.a / "share/new-lang/sdk.json"
        info = json.loads(metadata.read_text())
        info.update(name="new-lang", version="0.3.1")
        metadata.write_text(json.dumps(info))
        seal(self.a)

    def test_legacy_selection(self):
        self.legacy_kit()
        switch(self.home, self.a)
        journal = self.home / ".syntrel-selection.json"
        old = self.home / ".new-lang-selection.json"
        journal.rename(old)
        original = old.read_bytes()
        replace = os.replace

        def fail(src, dst):
            if dst == self.current:
                raise OSError("interrupted")
            replace(src, dst)

        with patch.object(os, "replace", fail), self.assertRaisesRegex(OSError, "interrupted"):
            self.update("next")
        self.assertEqual(self.current.resolve(), self.a)
        new = self.update("next")
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), self.a)
        self.assertEqual(old.read_bytes(), original)
        self.assertEqual(sdk["read_selection"](self.home)[1]["path"], str(new))
        journal.write_text("{}")
        with self.assertRaisesRegex(ValueError, "invalid SDK selection"):
            sdk["read_selection"](self.home)

    def test_legacy_archive(self):
        self.legacy_kit()
        archive = self.root / "old.tar.gz"
        sdk["archive_sdk"](self.a, archive)
        with tarfile.open(archive) as tar:
            self.assertIn("new-lang-sdk/bin/new-lang", tar.getnames())
        sdk["install"](self.home, archive)
        first = self.current.resolve()
        self.assertEqual(sdk["pilot_source"](first), first / "share/new-lang/examples/log_summary.lang")
        self.assertEqual((first / "manifest.json").read_bytes(), (self.a / "manifest.json").read_bytes())
        self.update("next")
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), first)
        with self.assertRaisesRegex(ValueError, "outside"):
            sdk["update"](first, self.root, "Release")

    def test_mixed_layout(self):
        self.legacy_kit()
        other = self.a / "share/syntrel"
        other.mkdir()
        (other / "sdk.json").write_text("{}")
        seal(self.a)
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            switch(self.home, self.a)
        self.assertFalse(self.current.exists())

    def test_install_archive(self):
        install = sdk["install"]
        first, second = self.root / "first.tar.gz", self.root / "second.tar.gz"
        (self.b / "revision").write_text("new")
        seal(self.b)
        sdk["archive_sdk"](self.a, first)
        sdk["archive_sdk"](self.b, second)
        install(self.home, first, sdk["file_digest"](first))
        old = self.current.resolve()
        install(self.home, second)
        new = self.current.resolve()
        self.assertNotEqual(old, new)
        self.assertEqual((new / "revision").read_text(), "new")
        install(self.home, second)
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), old)
        install(self.home, second)
        self.assertEqual(self.current.resolve(), new)

    def test_failed_install_keeps_rollback(self):
        old, active = self.update("previous"), self.update("active")
        archive = self.root / "kit.tar.gz"
        sdk["archive_sdk"](self.a, archive)
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            sdk["install"](self.home, archive, "0" * 64)
        archive.write_bytes(archive.read_bytes()[:-4])
        with self.assertRaises(EOFError):
            sdk["install"](self.home, archive)
        for name, kind in (("bin/syntrel", tarfile.REGTYPE), ("link", tarfile.SYMTYPE),
                           ("../outside", tarfile.REGTYPE)):
            with self.subTest(name=name), tarfile.open(archive, "w:gz") as tar:
                tar.addfile(tarfile.TarInfo("syntrel-sdk/bin/syntrel"))
                member = tarfile.TarInfo("syntrel-sdk/" + name)
                member.type = kind
                tar.addfile(member)
            with self.assertRaises((ValueError, FileExistsError)):
                sdk["install"](self.home, archive)
        self.assertFalse((self.root / "outside").exists())
        (self.b / "bin/syntrel").write_text("#!/bin/sh\necho wrong\n")
        seal(self.b)
        bad = self.root / "bad.tar.gz"
        sdk["archive_sdk"](self.b, bad)
        with self.assertRaisesRegex(ValueError, "LLVM runtime mismatch"):
            sdk["install"](self.home, bad)
        self.assertEqual(self.current.resolve(), active)
        switch(self.home, None)
        self.assertEqual(self.current.resolve(), old)

    def test_export(self):
        archive = sdk["archive_sdk"]
        one, two = self.root / "one.tar.gz", self.root / "two.tar.gz"
        archive(self.a, one)
        os.utime(self.a / "bin/syntrel", (100, 100))
        archive(self.a, two)
        self.assertEqual(one.read_bytes(), two.read_bytes())
        with tarfile.open(one) as tar:
            paths = [member.name for member in tar]
            self.assertEqual(paths, sorted("syntrel-sdk/" + name
                                           for name in [*sdk["inventory"](self.a), "manifest.json"]))
            for member in tar.getmembers():
                self.assertEqual((member.uid, member.gid, member.mtime), (0, 0, 0))
                self.assertTrue(member.isfile())
                name = member.name.removeprefix("syntrel-sdk/")
                self.assertEqual(tar.extractfile(member).read(), (self.a / name).read_bytes())
            self.assertEqual(tar.getmember("syntrel-sdk/bin/syntrel").mode, 0o755)
        with self.assertRaisesRegex(ValueError, "already exists"):
            archive(self.b, one)
        self.assertEqual(one.read_bytes(), two.read_bytes())
        with self.assertRaisesRegex(ValueError, "outside"):
            archive(self.a, self.a / "nested.tar.gz")

    def test_export_interrupted(self):
        archive = sdk["archive_sdk"]
        dest = self.root / "out.tar.gz"
        original = sdk["verify"]

        def change(root, **kwargs):
            result = original(root, **kwargs)
            path = root / "lib/syntrel/liblang_process_launcher.a"
            path.write_bytes(b"changed")
            return result

        with patch.dict(archive.__globals__, verify=change):
            with self.assertRaisesRegex(ValueError, "changed while archiving"):
                archive(self.a, dest)
        self.assertFalse(dest.exists())
        self.assertEqual(set(self.root.iterdir()), {self.a, self.b})

    def test_archive(self):
        archive = self.root / "test.a"
        header = b"abc/".ljust(16) + b"1".ljust(12) + b"2".ljust(6) * 2 + b"100644  3         `\n"
        data = b"!<arch>\n" + (header + b"abc\n") * 2
        archive.write_bytes(data)
        sdk["normalize_archive"](archive)
        self.assertEqual(archive.read_bytes(), data.replace(header[16:40], b"0".ljust(12) + b"0".ljust(6)*2))
        archive.write_bytes(data[:-2])
        with self.assertRaisesRegex(ValueError, "truncated"):
            sdk["normalize_archive"](archive)
        self.assertEqual(archive.read_bytes(), data[:-2])


if __name__ == "__main__":
    unittest.main()
