#!/bin/sh
# Check the C ABI with both a scalar entry and the Edge list-based entry.
set -eu
cli=${1:?expected a path to syntrel}
profile=${2:?expected linux-riscv64, linux-loong64 or linux-ppc64le}
shift 2
case "$profile" in
    linux-riscv64) target=riscv64-linux-musl ;;
    linux-loong64) target=loongarch64-linux-musl ;;
    linux-ppc64le) target=powerpc64le-linux-musl ;;
    *) echo "Unsupported ABI test profile: $profile" >&2; exit 2 ;;
esac
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$cli" emit-object "$here/../examples/working/fixed_add.lsyn" add "$tmp/add.o" "$profile"
zig cc -Os -target "$target" -I"$here/include" -static \
    "$here/../examples/portable/driver.c" "$tmp/add.o" -o "$tmp/add"
"$@" "$tmp/add"
"$cli" emit-object "$here/../examples/edge/http/websocket/portable.lsyn" inspect "$tmp/frame.o" "$profile"
zig cc -Os -target "$target" -I"$here/include" -c "$here/portable/check_frame.c" -o "$tmp/main.o"
altivec=
if [ "$profile" = linux-ppc64le ]; then altivec=-faltivec-src-compat=gcc; fi
zig c++ ${altivec:+"$altivec"} -Os -target "$target" -std=c++20 -static -I"$here/include" \
    "$here/runtime/bigint.cpp" "$here/runtime/blob.cpp" "$here/runtime/list.cpp" \
    "$here/runtime/list_wire.cpp" "$tmp/main.o" "$tmp/frame.o" -o "$tmp/frame"
"$@" "$tmp/frame"
