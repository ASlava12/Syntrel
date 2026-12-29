#!/bin/sh
# Build a shared set of process probes for execution on the target OS.
set -eu
cli=${1:?expected a path to syntrel}
out=${2:?expected an output directory}
profile=${3:?expected a target profile}
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
examples="$here/../examples"
mkdir -p "$out"
build() {
    name=$1
    shift
    "$cli" build --target "$profile" "$@" "$out/$name"
}
build float "$here/tests/fixtures/portable_float.lsyn"
build tasks --wall-ms 10000 --trace "$here/tests/fixtures/portable_tasks.lsyn"
build tcp --wall-ms 30000 "$here/tests/fixtures/tcp_tasks.lsyn"
build kv "$examples/kv/src/main.lsyn"
build edge --wall-ms 60000 "$examples/edge/src/worker.lsyn"
build client --wall-ms 10000 "$examples/edge/http/reference/client.lsyn"
cp "$examples/edge/site.json" "$examples/edge/beta.json" "$examples/edge/sites.json" "$out/"
cp "$here/tests/openbsd_process.sh" "$out/test.sh"
printf 'Hello, Syntrel' >"$out/body"
