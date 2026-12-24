#!/bin/sh
# Build in a temporary directory; never install LLVM or retain a build cache.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
temp=$(mktemp -d "${TMPDIR:-/tmp}/new-lang-core.XXXXXXXX")
trap 'rm -rf -- "$temp"' 0
trap 'exit 130' 2
trap 'exit 143' 15
if [ -n "${LLVM_CONFIG:-}" ]; then
    llvm_config=$LLVM_CONFIG
elif command -v llvm-config-23 >/dev/null 2>&1; then
    llvm_config=$(command -v llvm-config-23)
elif command -v llvm-config >/dev/null 2>&1; then
    llvm_config=$(command -v llvm-config)
elif [ -x /opt/homebrew/opt/llvm/bin/llvm-config ]; then
    llvm_config=/opt/homebrew/opt/llvm/bin/llvm-config
else
    echo 'LLVM 23.1 is required; set LLVM_CONFIG to its llvm-config executable' >&2
    exit 1
fi
if [ -n "${CXX:-}" ]; then
    compiler=$CXX
elif [ -x "$("$llvm_config" --bindir)/clang++" ]; then
    compiler=$("$llvm_config" --bindir)/clang++
else
    # Debian and Ubuntu package LLVM development files separately from Clang.
    compiler=$(command -v c++) || { echo 'Set CXX to a C++20 compiler' >&2; exit 1; }
fi
cmake -S "$here" -B "$temp" -DLLVM_DIR="$("$llvm_config" --cmakedir)" \
    -DCMAKE_CXX_COMPILER="$compiler" \
    -DCMAKE_BUILD_TYPE="${LANG_BUILD_TYPE:-Debug}" \
    -DLANG_REQUIRE_LLVM_VERSION="${LANG_REQUIRE_LLVM_VERSION:-}" "$@"
cmake --build "$temp" --parallel "${LANG_JOBS:-4}"
ctest --test-dir "$temp" --output-on-failure --no-tests=error
