#!/bin/sh
# Cross-build a soft-float O32 runtime with Zig's musl C/C++ toolchain.
# The resulting Linux executables are static and run without a sysroot.
set -eu
cli=${1:-syntrel}
case "$cli" in /*) ;; */*) cli="$PWD/$cli" ;; esac
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
zig=${ZIG:-zig}

compile_c() {
    "$zig" cc -target "$arch-linux-musleabi" -mcpu=mips32r2 -O1 -Iinclude -std=c11 "$@"
}
compile_cpp() {
    "$zig" c++ -target "$arch-linux-musleabi" -mcpu=mips32r2 -O1 -Iinclude -std=c++20 "$@"
}
execute_test() {
    name=$1
    shift
    compile_cpp -static "$@" "$tmp/bigint.o" "$tmp/blob.o" "$tmp/list.o" "$tmp/list_wire.o" -o "$tmp/$name"
    "$runner" "$tmp/$name"
    echo "$target $name OK"
}

for arch in mips mipsel; do
    case "$arch" in
        mips) target=linux-mips; runner=${QEMU_MIPS:-qemu-mips} ;;
        mipsel) target=linux-mipsle; runner=${QEMU_MIPSEL:-qemu-mipsel} ;;
    esac
    "$cli" emit-object ../examples/edge/http/websocket/portable.lsyn inspect "$tmp/frame.o" "$target" --report
    "$cli" emit-object tests/fixtures/portable_values.lsyn inspect "$tmp/values.o" "$target"
    "$cli" emit-entry tests/fixtures/byte_blocks.lsyn "$tmp/blocks.o" "$target"
    for unit in bigint blob list list_wire; do
        compile_cpp -c "runtime/$unit.cpp" -o "$tmp/$unit.o"
    done
    compile_c -c portable/check_frame.c -o "$tmp/main.o"
    execute_test frame "$tmp/main.o" "$tmp/frame.o"
    compile_c -c tests/portable_values.c -o "$tmp/main.o"
    execute_test values "$tmp/main.o" "$tmp/values.o"
    compile_c -DBYTE_BLOCKS -c tests/portable_values.c -o "$tmp/main.o"
    execute_test blocks "$tmp/main.o" "$tmp/blocks.o"
    for unit in bigint blob list; do
        execute_test "$unit-test" "tests/${unit}_runtime_tests.cpp"
    done
done
