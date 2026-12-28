#!/bin/sh
set -eu
edge=$(dirname "$0")/../..
contract="$edge/http/contract"
tmp=$(mktemp "$edge/src/http1_request.XXXXXXXX")
trap 'rm -f "$tmp"' EXIT
"${SYNTREL:-syntrel}" start "$contract/generate.lsyn" "$contract/request.json" > "$tmp"
chmod 644 "$tmp"
mv "$tmp" "$edge/src/http1_request.lsyn"
