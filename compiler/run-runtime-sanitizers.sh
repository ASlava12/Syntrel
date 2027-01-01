#!/bin/sh
# Check the portable runtime directly with host ASan/UBSan or TSan; no LLVM needed.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
temp=$(mktemp -d "${TMPDIR:-/tmp}/syntrel-runtime-sanitized.XXXXXXXX")
trap 'rm -rf -- "$temp"' 0
trap 'exit 130' 2
trap 'exit 143' 15
cxx=${CXX:-clang++}
case ${1:-} in
    --thread)
        sanitizer=thread
        export TSAN_OPTIONS="${TSAN_OPTIONS:+$TSAN_OPTIONS:}halt_on_error=1"
        ;;
    "")
        sanitizer=address,undefined
        ;;
    *) echo "usage: $0 [--thread]" >&2; exit 2 ;;
esac
if [ "$sanitizer" != thread ]; then
    export UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}halt_on_error=1"
    for component in bigint blob console; do
        "$cxx" -std=c++20 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
            -I "$here/include" "$here/runtime/$component.cpp" "$here/tests/${component}_runtime_tests.cpp" -o "$temp/$component"
        "$temp/$component"
    done

    "$cxx" -std=c++20 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$here/include" "$here/runtime/list.cpp" "$here/runtime/list_wire.cpp" "$here/runtime/bigint.cpp" "$here/runtime/blob.cpp" \
        "$here/tests/list_runtime_tests.cpp" -o "$temp/list"
    "$temp/list"
fi

# Instrument the worker and the reactor together. Link the stalled backend
# separately: it supplies its own file operations at deterministic barriers.
compile_runtime() {
    "$cxx" -std=c++20 -O1 -g -pthread "-fsanitize=$sanitizer" -fno-omit-frame-pointer \
        -I "$here/include" "$@"
}
for component in blob files tasks; do
    compile_runtime -c "$here/runtime/$component.cpp" -o "$temp/$component.o"
done
for test in tcp_runtime tcp_read; do
    compile_runtime -c "$here/tests/${test}_tests.cpp" -o "$temp/$test.o"
done
for backend in native poll; do
    echo "TCP $backend ($sanitizer)"
    if [ "$backend" = poll ]; then
        compile_runtime -DSYNTREL_TCP_POLL -c "$here/runtime/tcp.cpp" -o "$temp/tcp.o"
    else
        compile_runtime -c "$here/runtime/tcp.cpp" -o "$temp/tcp.o"
    fi
    compile_runtime "$temp/tcp.o" "$temp/blob.o" "$temp/files.o" "$temp/tasks.o" "$temp/tcp_runtime.o" -o "$temp/tcp"
    compile_runtime "$temp/tcp.o" "$temp/blob.o" "$temp/tcp_read.o" -o "$temp/tcp-read"
    python3 -c 'import subprocess, sys
for test in sys.argv[1:]:
    subprocess.run([test], check=True, timeout=60)' "$temp/tcp" "$temp/tcp-read"
done

for component in list bigint; do
    compile_runtime -c "$here/runtime/$component.cpp" -o "$temp/$component.o"
done
compile_worker_test() {
    compile_runtime "$temp/tasks.o" "$temp/list.o" "$temp/bigint.o" "$temp/blob.o" "$@"
}
compile_worker_test "$here/tests/task_memory_tests.cpp" -o "$temp/task-memory"
"$temp/task-memory"

compile_worker_test "$here/runtime/child_process.cpp" "$here/tests/child_reader_tests.cpp" -o "$temp/child-reader"
python3 -c 'import subprocess, sys
status = subprocess.run([sys.argv[1]], timeout=60).returncode
if status not in (0, 77):
    raise SystemExit(status)' "$temp/child-reader"

compile_runtime "$temp/tasks.o" "$temp/files.o" "$here/runtime/file_tasks.cpp" \
    "$temp/blob.o" "$here/tests/task_scope.cpp" -o "$temp/file-scope"
(cd "$temp" && ./file-scope)

compile_runtime "$temp/files.o" "$temp/blob.o" \
    "$here/tests/file_publication.cpp" -o "$temp/file-publication"
python3 "$here/tests/file_publication.py" "$temp/file-publication"
