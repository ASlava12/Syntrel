#!/bin/sh
# Link task_borrow.lsyn:trial against the target runtime, then run both checks.
set -eu
object=${1:?expected the trial object}
shift
case "$object" in /*) ;; *) object="$PWD/$object" ;; esac
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc=${CC:-cc}
cxx=${CXX:-c++}
static=
if [ "$#" -gt 0 ]; then static=-static; fi
"$cc" -std=c11 -O2 -Iinclude -c portable/check_task_borrow.c -o "$tmp/main.o"
for unit in bigint blob list list_wire tasks; do
    "$cxx" -std=c++20 -pthread -O1 -Iinclude -c "runtime/$unit.cpp" -o "$tmp/$unit.o"
done
link() {
    "$cxx" -std=c++20 -pthread -O1 -Iinclude $static "$@" "$tmp/bigint.o" "$tmp/blob.o" \
        "$tmp/list.o" "$tmp/list_wire.o" "$tmp/tasks.o"
}
"$cxx" -std=c++20 -pthread -O1 -Iinclude $static tests/blob_runtime_tests.cpp "$tmp/blob.o" -o "$tmp/blob"
link tests/task_memory_tests.cpp -o "$tmp/memory"
link "$tmp/main.o" "$object" -o "$tmp/borrow"
"$@" "$tmp/blob"
echo "blob_runtime passed"
"$@" "$tmp/memory"
echo "task_memory passed"
"$@" "$tmp/borrow"
echo "task_borrow:trial passed"
