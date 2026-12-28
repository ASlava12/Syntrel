#!/bin/sh
# Execute a cross-compiled Edge frame object against the target runtime.
# The build host only needs the ARM cross toolchain and QEMU user mode.
set -eu
object=${1:?pass the linux-arm object generated from websocket/portable.lsyn}
case "$object" in /*) ;; *) object="$PWD/$object" ;; esac
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc=${ARM_CC:-arm-linux-gnueabihf-gcc}
cxx=${ARM_CXX:-arm-linux-gnueabihf-g++}
qemu=${QEMU_ARM:-qemu-arm}

"$cc" -std=c11 -O2 -Iinclude -c portable/check_frame.c -o "$tmp/main.o"
for unit in bigint blob list list_wire; do
    "$cxx" -std=c++20 -O1 -Iinclude -c "runtime/$unit.cpp" -o "$tmp/$unit.o"
done
set -- "$tmp/bigint.o" "$tmp/blob.o" "$tmp/list.o" "$tmp/list_wire.o"
"$cxx" -static "$tmp/main.o" "$object" "$@" -o "$tmp/frame"
"$qemu" "$tmp/frame"
for unit in bigint blob list; do
    "$cxx" -std=c++20 -O1 -static -Iinclude "tests/${unit}_runtime_tests.cpp" "$@" -o "$tmp/$unit"
    "$qemu" "$tmp/$unit"
done
