#!/bin/sh
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
exec sh "$here/build-posix-process.sh" "${1:?expected a path to syntrel}" "${2:?expected an output directory}" openbsd-x64
