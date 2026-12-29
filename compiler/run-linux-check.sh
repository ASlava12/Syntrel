#!/bin/sh
# Usage: sh compiler/run-linux-check.sh <syntrel> <linux-ARCH|android-ARCH> [qemu-user]
set -eu
cli=${1:?expected a path to syntrel}
target=${2:?expected linux-ARCH or android-ARCH}
shift 2
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() {
    "$cli" build --target "$target" "$@"
}
build "$here/tests/fixtures/tcp_echo.lsyn" "$tmp/server"
build "$here/../examples/working/file_copy.lsyn" "$tmp/files"
build --steps 1 --trace --wall-ms 5000 "$here/../examples/working/file_copy.lsyn" "$tmp/limited"
for unit in stream_scope tcp_tasks portable_offset; do
    build "$here/tests/fixtures/$unit.lsyn" "$tmp/$unit"
done
build "$here/tests/fixtures/portable_float.lsyn" "$tmp/portable_float"
case "$target" in
    linux-*)
        build --blob-bytes 8192 "$here/tests/fixtures/portable_capture.lsyn" "$tmp/portable_capture"
        python3 -B "$here/tests/portable_capture.py" run "$@" "$tmp/portable_capture" ;;
    android-*) python3 -B "$here/tests/android_elf.py" "$target" "$tmp"/* ;;
esac
python3 -B "$here/tests/portable_float.py" "$@" "$tmp/portable_float"
python3 -B "$here/tests/portable_process.py" "$tmp" "$@"
