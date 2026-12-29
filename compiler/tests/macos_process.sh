#!/bin/sh
# On Apple Silicon with Rosetta, pass arm64 x86_64 to exercise each slice.
set -eu
cli=${1:?expected a path to syntrel}
shift
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
sh "$here/../build-posix-process.sh" "$cli" "$work/apps" macos-universal
cd "$work/apps"
if [ "$#" -eq 0 ]; then
    set -- "$(uname -m)"
fi
for arch do
    case "$arch" in arm64|x86_64) ;; *) echo "Unsupported macOS architecture: $arch" >&2; exit 2 ;; esac
    mkdir "$work/$arch"
    cp *.json body test.sh "$work/$arch"
    for app in float tasks tcp kv edge client; do
        codesign --verify --all-architectures "$app"
        lipo "$app" -verify_arch arm64
        lipo "$app" -verify_arch x86_64
        lipo "$app" -thin "$arch" -output "$work/$arch/$app"
    done
    echo "Testing $arch"
    (cd "$work/$arch" && sh test.sh)
done
