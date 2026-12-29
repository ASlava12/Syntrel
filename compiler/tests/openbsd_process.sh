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
# The OpenBSD installer has a shell but no Python. Verify the IEEE bytes
# inside the program and compare the emitted text here.
check_float() {
    actual=$(./float "$1" "$2" --roundtrip)
    if [ "$actual" != "$3" ]; then
        echo "Float mismatch for $1 $2: $actual" >&2
        exit 1
    fi
}
check_float 9 2.5 '9.0 2.5 3.0 1.75'
check_float 0.25 0.1 '0.25 0.1 0.5 0.55'
check_float -0 -0 '-0.0 -0.0 0.0 0.5'
check_float 1e-45 5e-324 '1e-45 5e-324 3.743392e-23 0.5'
check_float 16777217 9007199254740993 '16777216.0 9007199254740992.0 4096.0 4503599627370496.0'
check_float inf -inf 'inf -inf inf -inf'
status=0
./float 1e39 0 --roundtrip || status=$?
[ "$status" = 3 ]
status=0
./float 0 1e309 --roundtrip || status=$?
[ "$status" = 4 ]
echo 'Float32/64 arithmetic, text and round trips OK'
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
