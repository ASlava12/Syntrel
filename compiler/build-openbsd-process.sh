#!/bin/sh
# Build the execution probes on the SDK host, then copy the directory to OpenBSD.
set -eu
cli=${1:?expected a path to syntrel}
out=${2:?expected an output directory}
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
examples="$here/../examples"
mkdir -p "$out"
build() {
    name=$1
    shift
    "$cli" build --target openbsd-x64 "$@" "$out/$name"
}
build tasks --wall-ms 10000 --trace "$here/tests/fixtures/portable_tasks.lsyn"
build tcp --wall-ms 30000 "$here/tests/fixtures/tcp_tasks.lsyn"
build kv "$examples/kv/src/main.lsyn"
build edge --wall-ms 60000 "$examples/edge/src/worker.lsyn"
build client --wall-ms 10000 "$examples/edge/http/reference/client.lsyn"
cp "$examples/edge/site.json" "$examples/edge/beta.json" "$examples/edge/sites.json" "$out/"
cp "$here/tests/openbsd_process.sh" "$out/test.sh"
printf 'Hello, Syntrel' >"$out/body"
