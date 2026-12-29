#!/bin/sh
# A dedicated build keeps sanitizer flags out of normal compiler and SDK builds.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build="$root/build-fuzz"
llvm_config=${LLVM_CONFIG:-llvm-config}
bindir=$("$llvm_config" --bindir)
export PATH="$bindir:$PATH"
cmake --fresh -S "$root" -B "$build" -DLLVM_DIR="$("$llvm_config" --cmakedir)" \
    -DCMAKE_C_COMPILER="$bindir/clang" -DCMAKE_CXX_COMPILER="$bindir/clang++" \
    -DCMAKE_CXX_FLAGS="-O1 -gline-tables-only" -DBUILD_TESTING=ON \
    -DLANG_FUZZ_FRONTEND=ON -DLANG_FUZZ_BLOB=ON -DLANG_FUZZ_COLLECTIONS=ON \
    -DLANG_FUZZ_MIXED=ON -DLANG_TSAN_RUNTIME=ON -DLANG_ASAN_RUNTIME=ON -DLANG_ASAN_AOT=ON -DLANG_TSAN_AOT=ON
cmake --build "$build" --parallel "${LANG_JOBS:-4}" --target \
    lang-fuzz-frontend lang-fuzz-blob lang-fuzz-collections lang-fuzz-mixed lang-sanitizer-emit lang-asan-runtime lang-tsan-runtime
ctest --test-dir "$build" -L '^(fuzz|tsan|asan|ubsan)$' --output-on-failure --no-tests=error
