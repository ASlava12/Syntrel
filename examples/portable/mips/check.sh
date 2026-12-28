#!/bin/sh
# Usage: sh examples/portable/mips/check.sh path/to/syntrel
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root="$here/../../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for arch in mips mipsel; do
    case "$arch" in
        mips) target=linux-mips; runner=${QEMU_MIPS:-qemu-mips} ;;
        mipsel) target=linux-mipsle; runner=${QEMU_MIPSEL:-qemu-mipsel} ;;
    esac
    for test in ADD MIXED; do
        case "$test" in
            ADD) src="$root/examples/working/fixed_add.lsyn"; fn=add ;;
            MIXED) src="$here/mixed.lsyn"; fn=convert ;;
        esac
        "${1:-syntrel}" emit-object "$src" "$fn" "$tmp/value.o" "$target" --report
        "${CLANG:-clang}" -target "$arch-linux-gnu" -march=mips32r2 -msoft-float -ffreestanding \
            -fno-pic -O2 "-D$test" -I"$root/compiler/include" "$here/probe.c" -c -o "$tmp/probe.o"
        "${LD_LLD:-ld.lld}" -static -e _start "$tmp/probe.o" "$tmp/value.o" -o "$tmp/probe"
        "$runner" "$tmp/probe"
    done
    echo "$target O32 OK"
done
