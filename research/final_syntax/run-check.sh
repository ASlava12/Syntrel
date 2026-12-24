#!/bin/sh
# Install only a pinned research parser in a temporary directory.
# No package cache, no compiler dependency, no global installation.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d /tmp/new-lang-syntax-check.XXXXXXXX)
trap 'rm -rf -- "$tmp"' 0
trap 'exit 130' 2
trap 'exit 143' 15
export PYTHONDONTWRITEBYTECODE=1
python_bin=${PYTHON:-python3}
# The identifier repertoire is pinned in a compact table. Older hosts need
# only the versioned normalization backend, never a permanent cache.
if "$python_bin" -c 'import unicodedata as u; assert tuple(map(int,u.unidata_version.split("."))) >= (16,0,0)' 2>/dev/null; then
    "$python_bin" -m pip install --disable-pip-version-check --no-cache-dir --no-compile \
        --target "$tmp" -r "$here/requirements.txt" --quiet
else
    "$python_bin" -m pip install --disable-pip-version-check --no-cache-dir --no-compile \
        --target "$tmp" -r "$here/requirements.txt" -r "$here/unicode-requirements.txt" --quiet
fi
export PYTHONPATH="$tmp"
if [ "${1-}" = "--all" ]; then
    if [ "$#" -ne 1 ]; then
        echo "--all does not take additional arguments" >&2
        exit 2
    fi
    "$python_bin" "$here/validate.py"
    "$python_bin" "$here/validate.py" --audit --strict
    "$python_bin" "$here/validate.py" --stress
    "$python_bin" "$here/validate.py" --layout
    "$python_bin" "$here/validate.py" --unicode
    "$python_bin" "$here/validate.py" --types
    "$python_bin" "$here/validate.py" --attributes
    "$python_bin" "$here/validate.py" --coverage
    "$python_bin" "$here/validate.py" --parser-audit
    "$python_bin" "$here/validate.py" --ergonomics
    "$python_bin" "$here/validate.py" --control
    "$python_bin" "$here/validate.py" --scope
    "$python_bin" "$here/validate.py" --patterns
    "$python_bin" "$here/validate.py" --diagnostics
    "$python_bin" "$here/validate.py" --format
    "$python_bin" "$here/validate.py" --assignments
    "$python_bin" "$here/validate.py" --pipelines
    "$python_bin" "$here/validate.py" --literals
    "$python_bin" "$here/validate.py" --composition
    "$python_bin" "$here/validate.py" --format-identity
    "$python_bin" "$here/validate.py" --documentation
    "$python_bin" "$here/validate.py" --coordinates
    "$python_bin" "$here/validate.py" --repl-audit
    "$python_bin" "$here/validate.py" --lint-names
else
    "$python_bin" "$here/validate.py" "$@"
fi
