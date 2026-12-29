#!/bin/sh
# Check the C ABI with integer, float and Edge list-based entries.
set -eu
cli=${1:?expected a path to syntrel}
profile=${2:?expected a Linux target}
shift 2
cpu=
case "$profile" in
    linux-arm) target=arm-linux-musleabihf; cpu=-mcpu=generic+v7a+vfp3d16-neon-d32 ;;
    linux-arm64) target=aarch64-linux-musl ;;
    linux-mips) target=mips-linux-musleabi; cpu=-mcpu=mips32r2 ;;
    linux-mipsle) target=mipsel-linux-musleabi; cpu=-mcpu=mips32r2 ;;
    linux-x64) target=x86_64-linux-musl ;;
    linux-386) target=x86-linux-musl ;;
    linux-mips64) target=mips64-linux-muslabi64 ;;
    linux-mips64le) target=mips64el-linux-muslabi64 ;;
    linux-ppc64) target=powerpc64-linux-musl ;;
    linux-s390x) target=s390x-linux-musl ;;
    linux-riscv64) target=riscv64-linux-musl ;;
    linux-loong64) target=loongarch64-linux-musl ;;
    linux-ppc64le) target=powerpc64le-linux-musl ;;
    *) echo "Unsupported ABI test profile: $profile" >&2; exit 2 ;;
esac
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$cli" emit-object "$here/../examples/working/fixed_add.lsyn" add "$tmp/add.o" "$profile"
zig cc -Os -target "$target" ${cpu:+"$cpu"} -I"$here/include" -static \
    "$here/../examples/portable/driver.c" "$tmp/add.o" -o "$tmp/add"
"$@" "$tmp/add"
"$cli" emit-object "$here/../examples/edge/http/websocket/portable.lsyn" inspect "$tmp/frame.o" "$profile"
zig cc -Os -target "$target" ${cpu:+"$cpu"} -I"$here/include" -c "$here/portable/check_frame.c" -o "$tmp/main.o"
altivec=
if [ "$profile" = linux-ppc64le ] || [ "$profile" = linux-ppc64 ]; then altivec=-faltivec-src-compat=gcc; fi
zig c++ ${altivec:+"$altivec"} -Os -target "$target" ${cpu:+"$cpu"} -std=c++20 -static -I"$here/include" \
    "$here/runtime/bigint.cpp" "$here/runtime/blob.cpp" "$here/runtime/list.cpp" \
    "$here/runtime/list_wire.cpp" "$tmp/main.o" "$tmp/frame.o" -o "$tmp/frame"
"$@" "$tmp/frame"
"$cli" emit-object "$here/../examples/working/floating.lsyn" average "$tmp/average.o" "$profile"
zig cc -Os -target "$target" ${cpu:+"$cpu"} -I"$here/include" -c "$here/portable/check_float.c" -o "$tmp/float-main.o"
zig c++ -Os -target "$target" ${cpu:+"$cpu"} -std=c++20 -static -I"$here/include" \
    "$here/runtime/float.cpp" "$here/runtime/float_power.cpp" "$here/runtime/float_text.cpp" \
    "$tmp/float-main.o" "$tmp/average.o" -o "$tmp/average"
"$@" "$tmp/average"
