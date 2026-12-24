#!/bin/sh
# Check the portable runtime directly with host ASan/UBSan or TSan; no LLVM needed.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
temp=$(mktemp -d "${TMPDIR:-/tmp}/new-lang-runtime-sanitized.XXXXXXXX")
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

"$cxx" -std=c++20 -O1 -g -pthread "-fsanitize=$sanitizer" -fno-omit-frame-pointer \
    -I "$here/include" "$here/runtime/tasks.cpp" "$here/runtime/list.cpp" "$here/runtime/bigint.cpp" "$here/runtime/blob.cpp" \
    "$here/tests/task_memory_tests.cpp" -o "$temp/task-memory"
"$temp/task-memory"

"$cxx" -std=c++20 -O1 -g -pthread "-fsanitize=$sanitizer" -fno-omit-frame-pointer \
    -I "$here/include" "$here/runtime/tasks.cpp" "$here/runtime/files.cpp" "$here/runtime/file_tasks.cpp" \
    "$here/runtime/blob.cpp" "$here/tests/task_scope.cpp" -o "$temp/file-scope"
(cd "$temp" && ./file-scope)

"$cxx" -std=c++20 -O1 -g -pthread "-fsanitize=$sanitizer" -fno-omit-frame-pointer \
    -I "$here/include" "$here/runtime/files.cpp" "$here/runtime/blob.cpp" \
    "$here/tests/file_publication.cpp" -o "$temp/file-publication"
python3 "$here/tests/file_publication.py" "$temp/file-publication"
