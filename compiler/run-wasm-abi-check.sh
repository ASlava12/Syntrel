#!/bin/sh
set -eu
cli=${1:?expected a path to syntrel}
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
examples="$here/../examples"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

module() {
    "$cli" emit-object "$1" "$2" "$tmp/$2.o" js-wasm
    zig wasm-ld --no-entry --export=syntrel_entry --export-memory --export=__heap_base \
        "$tmp/$2.o" -o "$tmp/$2.wasm"
}
module "$examples/working/fixed_add.lsyn" add
module "$examples/edge/http/http2/fragments.lsyn" overhead
node "$examples/portable/wasm.mjs" "$tmp/add.wasm" "$tmp/overhead.wasm"

"$cli" emit-object "$examples/working/fixed_add.lsyn" add "$tmp/wasi.o" wasip1-wasm
zig cc -target wasm32-wasi -Os -I"$here/include" "$examples/portable/driver.c" \
    "$tmp/wasi.o" -o "$tmp/wasi.wasm"
wasmtime "$tmp/wasi.wasm"
