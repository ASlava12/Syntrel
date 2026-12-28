#!/bin/sh
# Optional cross-execution using already-installed static Linux toolchains
# and a locally available Docker image. Never download images or packages.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build=${1:-"$here/build"}
test_bin="$build/compiler/tests/lang-native-tests"
if [ ! -x "$test_bin" ] || [ ! -x "$build/compiler/syntrel" ]; then
    echo "Build syntrel and lang-native-tests first: $test_bin" >&2
    exit 1
fi
build=$(CDPATH= cd -- "$build" && pwd)
test_bin="$build/compiler/tests/lang-native-tests"
if [ -z "${LANG_AARCH64_CC:-}" ]; then LANG_AARCH64_CC=$(command -v aarch64-linux-musl-gcc || true); fi
if [ -z "${LANG_X86_64_CC:-}" ]; then LANG_X86_64_CC=$(command -v x86_64-linux-musl-gcc || true); fi
# Homebrew cross compilers need not be linked into PATH.
if [ -z "$LANG_AARCH64_CC" ] && [ -x /opt/homebrew/opt/aarch64-unknown-linux-musl/bin/aarch64-linux-musl-gcc ]; then
    LANG_AARCH64_CC=/opt/homebrew/opt/aarch64-unknown-linux-musl/bin/aarch64-linux-musl-gcc
fi
if [ -z "$LANG_X86_64_CC" ] && [ -x /opt/homebrew/opt/x86_64-unknown-linux-musl/bin/x86_64-linux-musl-gcc ]; then
    LANG_X86_64_CC=/opt/homebrew/opt/x86_64-unknown-linux-musl/bin/x86_64-linux-musl-gcc
fi
if [ -z "${LANG_AARCH64_CXX:-}" ]; then LANG_AARCH64_CXX=$(command -v aarch64-linux-musl-g++ || true); fi
if [ -z "${LANG_X86_64_CXX:-}" ]; then LANG_X86_64_CXX=$(command -v x86_64-linux-musl-g++ || true); fi
if [ -z "$LANG_AARCH64_CXX" ] && [ -x /opt/homebrew/opt/aarch64-unknown-linux-musl/bin/aarch64-linux-musl-g++ ]; then
    LANG_AARCH64_CXX=/opt/homebrew/opt/aarch64-unknown-linux-musl/bin/aarch64-linux-musl-g++
fi
if [ -z "$LANG_X86_64_CXX" ] && [ -x /opt/homebrew/opt/x86_64-unknown-linux-musl/bin/x86_64-linux-musl-g++ ]; then
    LANG_X86_64_CXX=/opt/homebrew/opt/x86_64-unknown-linux-musl/bin/x86_64-linux-musl-g++
fi
if [ -z "$LANG_AARCH64_CC" ] || [ -z "$LANG_X86_64_CC" ] || [ -z "$LANG_AARCH64_CXX" ] || [ -z "$LANG_X86_64_CXX" ]; then
    echo "Set LANG_AARCH64_CC/CXX and LANG_X86_64_CC/CXX to installed musl C/C++ toolchains" >&2
    exit 1
fi
image=${LANG_CROSS_IMAGE:-busybox:latest}
docker image inspect "$image" >/dev/null
tmp=$(mktemp -d "$build/syntrel-cross.XXXXXXXX")
trap 'rm -rf -- "$tmp"' 0
trap 'exit 130' 2
trap 'exit 143' 15
"$test_bin" --cross-fixtures "$tmp"
# Optional emulator runner instead of container binfmt. It is an executable
# path, invoked with exactly one argument (the artifact path), never eval'd.
run_cross() {
    arch=$1
    artifact=$2
    if [ "$arch" = x86_64 ] && [ -n "${LANG_X86_64_RUNNER:-}" ]; then
        "$LANG_X86_64_RUNNER" "$tmp/$artifact"
    else
        set --
        if [ "$arch" = x86_64 ] && [ -n "${LANG_CROSS_QEMU_RESERVED_VA:-}" ]; then
            # QEMU materializes the guest /proc/self/maps in a temporary file.
            set -- -e "QEMU_RESERVED_VA=$LANG_CROSS_QEMU_RESERVED_VA"
            if [ "$artifact" != "$arch-file-scope" ]; then
                set -- "$@" --tmpfs /tmp:size=4m
            fi
        fi
        if [ "$artifact" = "$arch-file-scope" ]; then
            set -- "$@" --tmpfs /tmp:size=8m --workdir /tmp
        fi
        docker run "$@" --pull never --rm --network none --read-only --cap-drop ALL \
            --security-opt no-new-privileges --mount "type=bind,source=$tmp,target=/artifacts,readonly" \
            --entrypoint "/artifacts/$artifact" "$image"
    fi
}
for arch in aarch64 x86_64; do
    case $arch in
        aarch64) cc=$LANG_AARCH64_CC; cxx=$LANG_AARCH64_CXX ;;
        x86_64) cc=$LANG_X86_64_CC; cxx=$LANG_X86_64_CXX ;;
    esac
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/bigint.cpp" -o "$tmp/$arch-runtime.o"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/blob.cpp" -o "$tmp/$arch-blob-runtime.o"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/console.cpp" -o "$tmp/$arch-console-runtime.o"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/process_runner.cpp" -o "$tmp/$arch-process-runner.o"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/process_main.cpp" -o "$tmp/$arch-process-launcher.o"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/list.cpp" -o "$tmp/$arch-list-slots.o"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/list_wire.cpp" -o "$tmp/$arch-list-wire.o"
    "$cxx" -std=c++20 -O2 -static -I "$here/compiler/include" \
        "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" \
        "$here/compiler/tests/list_runtime_tests.cpp" "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" \
        -o "$tmp/$arch-list-runtime"
    echo "Running Linux $arch typed List runtime"
    run_cross "$arch" "$arch-list-runtime"
    "$cxx" -std=c++20 -O2 -static -I "$here/compiler/include" "$here/compiler/tests/blob_runtime_tests.cpp" \
        "$tmp/$arch-blob-runtime.o" -o "$tmp/$arch-blob-test"
    echo "Running Linux $arch Text/Bytes runtime"
    run_cross "$arch" "$arch-blob-test"
    "$cxx" -std=c++20 -O2 -I "$here/compiler/include" -c "$here/compiler/runtime/files.cpp" -o "$tmp/$arch-files.o"
    "$cxx" -std=c++20 -O2 -pthread -static -I "$here/compiler/include" \
        "$here/compiler/tests/task_scope.cpp" "$here/compiler/runtime/tasks.cpp" "$here/compiler/runtime/file_tasks.cpp" \
        "$tmp/$arch-blob-runtime.o" "$tmp/$arch-files.o" -o "$tmp/$arch-file-scope"
    echo "Running Linux $arch readers and task scopes"
    (cd "$tmp" && run_cross "$arch" "$arch-file-scope")
    "$cxx" -std=c++20 -O2 -pthread -static -I "$here/compiler/include" \
        "$here/compiler/tests/task_memory_tests.cpp" "$here/compiler/runtime/tasks.cpp" \
        "$tmp/$arch-list-slots.o" "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$arch-task-memory"
    echo "Running Linux $arch managed tasks and cancellation"
    run_cross "$arch" "$arch-task-memory"
    if [ "$arch" != x86_64 ] || [ -z "${LANG_X86_64_RUNNER:-}" ]; then
        "$cc" -c "$here/compiler/tests/file_sync_failure.c" -o "$tmp/$arch-sync-failure.o"
        "$cxx" -std=c++20 -O2 -pthread -static -I "$here/compiler/include" \
            "$here/compiler/tests/full_volume.cpp" "$tmp/$arch-blob-runtime.o" "$tmp/$arch-files.o" \
            -o "$tmp/$arch-full-volume"
    fi
    # Optional: needs a dynamic musl loader and container binfmt for both targets.
    if [ "${LANG_CROSS_BUNDLES:-0}" = 1 ]; then
        python3 -B "$here/compiler/tests/cross_bundle.py" "$arch" "$cxx" "$tmp" "$image"
    fi
    for profile in O0 O2; do
        label="$arch-$profile"
        "$cc" -static -I "$here/compiler/include" "$tmp/driver.c" "$tmp/$label.o" -o "$tmp/$label"
        echo "Running Linux $label"
        run_cross "$arch" "$label"
        "$cc" -static -I "$here/compiler/include" "$tmp/numeric_driver.c" "$tmp/$label-numeric.o" -o "$tmp/$label-numeric"
        echo "Running Linux $label-numeric"
        run_cross "$arch" "$label-numeric"
        "$cxx" -static -I "$here/compiler/include" "$tmp/bigint_driver.cpp" "$tmp/$label-bigint.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-bigint"
        echo "Running Linux $label-bigint"
        run_cross "$arch" "$label-bigint"
        "$cxx" -static -I "$here/compiler/include" "$tmp/tuple_driver.cpp" "$tmp/$label-tuple.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-tuple"
        echo "Running Linux $label-tuple"
        run_cross "$arch" "$label-tuple"
        "$cxx" -static -I "$here/compiler/include" "$tmp/named_driver.cpp" "$tmp/$label-named.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-named"
        echo "Running Linux $label-named"
        run_cross "$arch" "$label-named"
        "$cxx" -static -I "$here/compiler/include" "$tmp/enum_driver.cpp" "$tmp/$label-enum.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-enum"
        echo "Running Linux $label-enum"
        run_cross "$arch" "$label-enum"
        "$cc" -static -I "$here/compiler/include" "$tmp/result_driver.c" "$tmp/$label-result.o" -o "$tmp/$label-result"
        echo "Running Linux $label-result"
        run_cross "$arch" "$label-result"
        "$cxx" -static -I "$here/compiler/include" "$tmp/refinement_driver.cpp" "$tmp/$label-refinement.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-refinement"
        echo "Running Linux $label-refinement"
        run_cross "$arch" "$label-refinement"
        "$cxx" -static -I "$here/compiler/include" "$tmp/conversion_driver.cpp" "$tmp/$label-conversion.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-conversion"
        echo "Running Linux $label-conversion"
        run_cross "$arch" "$label-conversion"
        "$cxx" -static -I "$here/compiler/include" "$tmp/creation_driver.cpp" "$tmp/$label-creation.o" "$tmp/$arch-runtime.o" -o "$tmp/$label-creation"
        echo "Running Linux $label-creation"
        run_cross "$arch" "$label-creation"
        "$cxx" -static -I "$here/compiler/include" "$tmp/blob_driver.cpp" "$tmp/$label-blob.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-blob"
        echo "Running Linux $label-blob"
        run_cross "$arch" "$label-blob"
        "$cxx" -static -I "$here/compiler/include" "$tmp/mixed_driver.cpp" "$tmp/$label-mixed.o" "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-mixed"
        echo "Running Linux $label-mixed"
        run_cross "$arch" "$label-mixed"
        "$cxx" -static -I "$here/compiler/include" "$tmp/sequence_driver.cpp" "$tmp/$label-sequence.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-sequence"
        echo "Running Linux $label-sequence"
        run_cross "$arch" "$label-sequence"
        "$cxx" -static -I "$here/compiler/include" "$tmp/array_driver.cpp" "$tmp/$label-array.o" "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-array"
        echo "Running Linux $label-array"
        run_cross "$arch" "$label-array"
        "$cc" -static -I "$here/compiler/include" "$tmp/indexed_write_driver.c" "$tmp/$label-indexed-write.o" -o "$tmp/$label-indexed-write"
        echo "Running Linux $label-indexed-write"
        run_cross "$arch" "$label-indexed-write"
        "$cxx" -static -I "$here/compiler/include" "$tmp/fixed_list_driver.cpp" "$tmp/$label-fixed-list.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" -o "$tmp/$label-fixed-list"
        echo "Running Linux $label-fixed-list"
        run_cross "$arch" "$label-fixed-list"
        "$cxx" -static -I "$here/compiler/include" "$tmp/mixed_list_driver.cpp" "$tmp/$label-mixed-list.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-mixed-list"
        echo "Running Linux $label-mixed-list"
        run_cross "$arch" "$label-mixed-list"
        "$cxx" -static -I "$here/compiler/include" "$tmp/iteration_driver.cpp" "$tmp/$label-iteration.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-iteration"
        echo "Running Linux $label-iteration"
        run_cross "$arch" "$label-iteration"
        "$cxx" -static -I "$here/compiler/include" "$tmp/access_driver.cpp" "$tmp/$label-access.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" -o "$tmp/$label-access"
        echo "Running Linux $label-access"
        run_cross "$arch" "$label-access"
        "$cxx" -static -I "$here/compiler/include" "$tmp/console_driver.cpp" "$tmp/$label-console.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-blob-runtime.o" "$tmp/$arch-console-runtime.o" -o "$tmp/$label-console"
        echo "Running Linux $label-console"
        run_cross "$arch" "$label-console"
        "$cxx" -static "$tmp/$label-process.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-blob-runtime.o" "$tmp/$arch-console-runtime.o" -o "$tmp/$label-process"
        echo "Running Linux $label-process"
        run_cross "$arch" "$label-process"
        "$cxx" -static "$tmp/$label-pure-process.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" -o "$tmp/$label-pure-process"
        echo "Running Linux $label-pure-process"
        run_cross "$arch" "$label-pure-process"
        "$build/compiler/syntrel" emit-process "-$profile" "$here/compiler/tests/fixtures/byte_blocks.lsyn" \
            "$tmp/$label-byte-blocks.o" "$arch-unknown-linux-musl"
        "$cxx" -static -pthread "$tmp/$label-byte-blocks.o" "$tmp/$arch-blob-runtime.o" \
            "$tmp/$arch-runtime.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" -o "$tmp/$label-byte-blocks"
        echo "Running Linux $label-byte-blocks"
        run_cross "$arch" "$label-byte-blocks"
        # musl may initially report only the mapped part of the main stack.
        for depth in 5000 10000000; do
            name="$label-stack-$depth"
            cat >"$tmp/$name.lsyn" <<EOF
function depth(n: Int[32]) -> Int[32]:
    if n == 0:
        return 0
    return depth(n - 1) + 1

@entry
function main() -> ExitStatus:
    assert depth($depth) == $depth
    return ExitStatus(0)
EOF
            "$build/compiler/syntrel" emit-process "-$profile" "$tmp/$name.lsyn" \
                "$tmp/$name.o" "$arch-unknown-linux-musl"
            "$cxx" -static -pthread "$tmp/$name.o" "$tmp/$arch-process-launcher.o" \
                "$tmp/$arch-process-runner.o" -o "$tmp/$name"
            echo "Running Linux $name"
            if [ "$depth" = 5000 ]; then
                run_cross "$arch" "$name"
            else
                status=0
                run_cross "$arch" "$name" 2>"$tmp/$name.err" || status=$?
                if [ "$status" != 1 ] || ! grep -Fq 'error[E_LIMIT]: insufficient native stack space' "$tmp/$name.err"; then
                    cat "$tmp/$name.err" >&2
                    exit 1
                fi
            fi
        done
        "$cxx" -static "$tmp/$label-script.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" \
            "$tmp/$arch-blob-runtime.o" "$tmp/$arch-console-runtime.o" -o "$tmp/$label-script"
        echo "Running Linux $label-script"
        run_cross "$arch" "$label-script"
        "$cxx" -static "$tmp/$label-formatted.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" \
            "$tmp/$arch-runtime.o" "$tmp/$arch-blob-runtime.o" "$tmp/$arch-console-runtime.o" -o "$tmp/$label-formatted"
        echo "Running Linux $label-formatted"
        run_cross "$arch" "$label-formatted"
        # The isolated tmpfs requires Docker execution, not a standalone emulator.
        if [ "$arch" != x86_64 ] || [ -z "${LANG_X86_64_RUNNER:-}" ]; then
            "$build/compiler/syntrel" emit-process "-$profile" "$here/examples/working/file_copy.lsyn" \
                "$tmp/$label-copy.o" "$arch-unknown-linux-musl"
            set -- "$tmp/$label-copy.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" \
                "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-blob-runtime.o" \
                "$tmp/$arch-runtime.o" "$tmp/$arch-files.o"
            "$cxx" -static -pthread "$@" -o "$tmp/$label-copy"
            "$cxx" -static -pthread "$@" "$tmp/$arch-sync-failure.o" -Wl,--wrap=fsync -o "$tmp/$label-copy-sync-error"
            python3 -B "$here/compiler/tests/cross_file_space.py" "$tmp/$label-copy" "$tmp/$arch-full-volume" "$image"
        fi
        "$build/compiler/syntrel" emit-process "-$profile" --steps 100000000 "$here/examples/working/log_summary.lsyn" \
            "$tmp/$label-log.o" "$arch-unknown-linux-musl"
        "$cxx" -static -pthread "$tmp/$label-log.o" "$tmp/$arch-process-launcher.o" "$tmp/$arch-process-runner.o" \
            "$tmp/$arch-list-slots.o" "$tmp/$arch-list-wire.o" "$tmp/$arch-blob-runtime.o" "$tmp/$arch-console-runtime.o" \
            "$tmp/$arch-runtime.o" "$tmp/$arch-files.o" -o "$tmp/$label-log"
        python3 -B "$here/compiler/tests/cross_log.py" "$tmp/$label-log" "$image"
        echo "Linux $label: scalar ABI, 65-bit division/shifts, arbitrary Int, product/sum/List ABI, iteration and runtime limits passed"
    done
done
