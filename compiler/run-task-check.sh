#!/bin/sh
# Link task_borrow.lsyn:trial and run the blob, task memory and ABI checks.
set -eu
run_tests() {
    dir=$1
    shift
    "$@" "$dir/blob"
    echo "blob_runtime passed"
    "$@" "$dir/memory"
    echo "task_memory passed"
    "$@" "$dir/borrow"
    echo "task_borrow:trial passed"
}
if [ "${1:-}" = --run-prebuilt ]; then
    shift
    run_tests . "$@"
    exit 0
fi
object=${1:?expected the trial object}
shift
case "$object" in /*) ;; *) object="$PWD/$object" ;; esac
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
zig_target=
zig_flags=
if [ "${1:-}" = --zig ]; then
    zig_target=$2
    shift 2
    case "$zig_target" in
        mips-linux-musleabi|mipsel-linux-musleabi) zig_flags=-mcpu=mips32r2 ;;
        powerpc64-linux-musl) zig_flags=-faltivec-src-compat=gcc ;;
        *) echo "Unsupported task ABI: $zig_target" >&2; exit 2 ;;
    esac
fi
compile() {
    tool=$1
    shift
    if [ -n "$zig_target" ]; then
        zig "$tool" -target "$zig_target" "$zig_flags" "$@"
    elif [ "$tool" = cc ]; then
        "${CC:-cc}" "$@"
    else
        "${CXX:-c++}" "$@"
    fi
}
static=
if [ "$#" -gt 0 ]; then static=-static; fi
compile cc -std=c11 -O2 -Iinclude -c portable/check_task_borrow.c -o "$tmp/main.o"
for unit in bigint blob list list_wire tasks; do
    compile c++ -std=c++20 -pthread -O1 -Iinclude -c "runtime/$unit.cpp" -o "$tmp/$unit.o"
done
link() {
    compile c++ -std=c++20 -pthread -O1 -Iinclude $static "$@" "$tmp/bigint.o" "$tmp/blob.o" \
        "$tmp/list.o" "$tmp/list_wire.o" "$tmp/tasks.o"
}
compile c++ -std=c++20 -pthread -O1 -Iinclude $static tests/blob_runtime_tests.cpp "$tmp/blob.o" -o "$tmp/blob"
link tests/task_memory_tests.cpp -o "$tmp/memory"
link "$tmp/main.o" "$object" -o "$tmp/borrow"
# For a host Zig build the container needs just the static executables.
if [ "${1:-}" = --archive ]; then
    COPYFILE_DISABLE=1 tar --format=ustar -cf - run-task-check.sh -C "$tmp" blob memory borrow
    exit 0
fi
run_tests "$tmp" "$@"
