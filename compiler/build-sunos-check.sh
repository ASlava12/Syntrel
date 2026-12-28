#!/bin/sh
# Cross-link small ABI checks using only the target's amd64 libc.so.1.
set -eu
cli=${1:?expected a path to syntrel}
profile=${2:?expected illumos-x64 or solaris-x64}
libc=${3:?expected the target lib/amd64/libc.so.1}
out=${4:?expected an output directory}
case "$profile" in
    illumos-x64|solaris-x64) ;;
    *) echo "Unsupported ABI test profile: $profile" >&2; exit 2 ;;
esac
target=$("$cli" targets | awk -v profile="$profile" '$1 == profile {print $2}')
test -n "$target"
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$out"

# These freestanding drivers use no argv, constructors, stdio or exit handlers.
cat >"$tmp/start.s" <<'ASM'
.text
.globl _start
_start:
    andq $-16, %rsp
    call main
    movl %eax, %edi
    call _exit@PLT
    ud2
ASM
clang --target="$target" -c "$tmp/start.s" -o "$tmp/start.o"
probe() {
    "$cli" emit-object "$here/../examples/$1" "$2" "$tmp/probe.o" "$profile"
    clang --target="$target" -ffreestanding -Os -I"$here/include" -c "$3" -o "$tmp/main.o"
    ld.lld --hash-style=sysv -z now --dynamic-linker /lib/amd64/ld.so.1 \
        "$tmp/start.o" "$tmp/main.o" "$tmp/probe.o" "$libc" -o "$out/$2"
}
probe working/fixed_add.lsyn add "$here/../examples/portable/driver.c"
probe edge/http/http2/fragments.lsyn overhead "$here/portable/check_http2.c"
