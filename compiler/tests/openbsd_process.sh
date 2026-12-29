#!/bin/sh
# Run from the output directory on OpenBSD amd64 or macOS with loopback enabled.
set -eu
umask 077
work=${TMPDIR:-/tmp}/syntrel-$$
mkdir "$work"
pid=
cleanup() {
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || :
        wait "$pid" 2>/dev/null || :
    fi
    rm -rf "$work"
}
trap cleanup EXIT
./tasks a b >"$work/tasks"
{
    read -r left
    read -r right
} <"$work/tasks"
[ "$left" = 'a 12 123456789012345678901234567932' ]
[ "$right" = 'b 24 123456789012345678901234567932' ]
status=0
./tasks deep x >"$work/trace" 2>&1 || status=$?
[ "$status" = 1 ]
read -r first <"$work/trace"
[ "$first" = 'error[E_LIMIT]: insufficient native stack space' ]
echo 'Tasks, integers and stack limit OK'
./kv "$work/store" put city Moscow
./kv "$work/store" put city Omsk
./kv "$work/store" recover "$work/compact"
[ "$(./kv "$work/compact" get city)" = Omsk ]
echo 'KV recovery OK'
./tcp
echo 'TCP tasks OK'
./edge --check sites.json
./edge --http-local sites.json >"$work/addr" &
pid=$!
for i in 1 2 3 4 5; do
    if [ -s "$work/addr" ]; then break; fi
    sleep 1
done
read -r address <"$work/addr"
case "$address" in
    127.0.0.1:*) ;;
    *) exit 1 ;;
esac
./client "${address##*:}" 2 body 500ms
echo 'Edge HTTP and Syntrel client OK'
