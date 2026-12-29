#!/bin/sh
# Cross-link against an existing OpenBSD amd64 sysroot. Run the probes on OpenBSD.
set -eu
cli=${1:?expected a path to syntrel}
sysroot=${2:?expected an OpenBSD amd64 sysroot}
out=${3:?expected an output directory}
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"
target=x86_64-unknown-openbsd
"$cli" emit-object "$here/../examples/working/fixed_add.lsyn" add "$tmp/add.o" openbsd-x64
clang --target="$target" --sysroot="$sysroot" -fuse-ld=lld -static -I"$here/include" \
    "$here/../examples/portable/driver.c" "$tmp/add.o" -o "$out/check"
"$cli" emit-object "$here/../examples/edge/http/websocket/portable.lsyn" inspect "$tmp/ws.o" openbsd-x64
clang --target="$target" --sysroot="$sysroot" -I"$here/include" -c "$here/portable/check_frame.c" -o "$tmp/main.o"
clang++ --target="$target" --sysroot="$sysroot" -std=c++20 -Os -fuse-ld=lld -static \
    -I"$here/include" -isystem "$sysroot/usr/include/c++/v1" \
    "$here/runtime/bigint.cpp" "$here/runtime/blob.cpp" "$here/runtime/list.cpp" "$here/runtime/list_wire.cpp" \
    "$tmp/main.o" "$tmp/ws.o" -lc++abi -lpthread -o "$out/frame"
"$cli" emit-object "$here/../examples/working/floating.lsyn" average "$tmp/avg.o" openbsd-x64
clang --target="$target" --sysroot="$sysroot" -I"$here/include" -c "$here/tests/openbsd_float.c" -o "$tmp/float-main.o"
clang++ --target="$target" --sysroot="$sysroot" -std=c++20 -Os -fuse-ld=lld -static \
    -I"$here/include" -isystem "$sysroot/usr/include/c++/v1" \
    "$here/runtime/float.cpp" "$here/runtime/float_power.cpp" "$here/runtime/float_text.cpp" \
    "$tmp/float-main.o" "$tmp/avg.o" -lc++abi -lpthread -o "$out/check_float"
