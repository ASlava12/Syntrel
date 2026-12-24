"""Exercise real ENOSPC for a Linux AOT program on bounded, ephemeral tmpfs."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary, observer, image = sys.argv[1:]
binary = Path(binary).resolve()
env = []
reserve = os.environ.get("LANG_CROSS_QEMU_RESERVED_VA")
if reserve and binary.name.startswith("x86_64-"):
    env = ["-e", f"QEMU_RESERVED_VA={reserve}", "--tmpfs", "/tmp:size=4m"]

with tempfile.TemporaryDirectory(dir=binary.parent) as tmp:
    root = Path(tmp)
    (root / "text").write_bytes("é\0a".encode() * 32768)
    (root / "bytes").write_bytes(bytes(range(256)) * 512)
    (root / "prior").write_bytes(b"old\0contents")
    subprocess.run([
        "docker", "run", *env, "--pull", "never", "--rm", "--network", "none",
        "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
        "--tmpfs", "/scratch:size=256k,nr_inodes=12", "--workdir", "/scratch",
        "--mount", f"type=bind,source={binary.parent},target=/artifacts,readonly",
        "--entrypoint", "/bin/sh", image, "-ec", r'''
        app=$1
        observer=$2
        inputs=$3
        test "$(stat -f -c %T .)" = tmpfs
        block=$(stat -f -c %S .)
        test "$((block * $(stat -f -c %a .)))" = 262144
        test "$(stat -f -c %d .)" = 11
        check_preserved() {
            test "$(stat -f -c '%a %d' .)" = "$free"
            test -z "$(find . -name '.new-lang-write-*')"
            if test "$existing" = yes; then
                test "$(stat -c %i report)" = "$inode"
                cmp report "$inputs/prior"
            else
                test ! -e report
            fi
        }
        # The second executable gets ENOSPC at fsync, even with ample space.
        # Its unsynchronized path must never call fsync.
        existing=yes
        for mode in bytes text; do
            set --
            if test "$mode" = text; then set -- --text; fi
            cp "$inputs/prior" report
            free=$(stat -f -c '%a %d' .)
            inode=$(stat -c %i report)
            rc=0
            msg=$("$app-sync-error" "$inputs/$mode" report "$@" --sync-data 2>&1) || rc=$?
            test "$rc" = 1
            test "$msg" = 'error[E_ENTRY_ERR]: entry returned Err(FileError.NoSpace)'
            check_preserved
            "$app-sync-error" "$inputs/$mode" report "$@"
            cmp "$inputs/$mode" report
            rm report
        done
        for existing in yes no; do
            for condition in full partial no-dir no-file; do
                if test "$existing" = yes; then
                    cp "$inputs/prior" report
                    inode=$(stat -c %i report)
                fi
                case "$condition" in
                    full|partial)
                        keep=0
                        if test "$condition" = partial; then keep=$((65536 / block)); fi
                        count=$(($(stat -f -c %a .) - keep))
                        dd if=/dev/zero of=pad bs="$block" count="$count" 2>/dev/null
                        test "$(stat -f -c %a .)" = "$keep"
                        ;;
                    no-dir|no-file)
                        keep=0
                        if test "$condition" = no-file; then keep=1; fi
                        n=$(stat -f -c %d .)
                        while test "$n" -gt "$keep"; do : > "pad$n"; n=$((n-1)); done
                        test "$(stat -f -c %d .)" = "$keep"
                        ;;
                esac
                free=$(stat -f -c '%a %d' .)
                "$observer"
                check_preserved
                for mode in bytes text; do
                    set --
                    if test "$mode" = text; then set -- --text; fi
                    for sync in off on; do
                        if test "$sync" = on; then set -- "$@" --sync-data; fi
                        rc=0
                        msg=$("$app" "$inputs/$mode" report "$@" 2>&1) || rc=$?
                        if test "$rc" != 1 || test "$msg" != 'error[E_ENTRY_ERR]: entry returned Err(FileError.NoSpace)'; then
                            echo "$condition $existing $mode $sync: $rc $msg" >&2
                            exit 1
                        fi
                        check_preserved
                    done
                done
                # Release only the fillers created on this temporary mount.
                rm pad*
                "$app" "$inputs/text" report --text --sync-data
                cmp "$inputs/text" report
                "$app" "$inputs/bytes" report --sync-data
                cmp "$inputs/bytes" report
                rm report
                test "$(stat -f -c %d .)" = 11
                test "$((block * $(stat -f -c %a .)))" = 262144
            done
        done
        ''', "full-volume", f"/artifacts/{binary.name}", f"/artifacts/{Path(observer).name}",
        f"/artifacts/{root.name}"], check=True, timeout=60)
print(f"{binary.name}: 512 runtime failures, 32 AOT failures and 16 successful retries on tmpfs, 2 delayed sync errors")
