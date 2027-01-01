#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: http as our compiler makes it, in the emulator ($PYTHON has the `unicorn` package), with server.py on this PC.
# What it says of every kind of answer is tested in tests/test_http_cmd.c, over the built-in command and the program. After sdk/tools/libc.sh
# with the same compiler.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
work=$(mktemp -d)
server=
trap '[ -z "$server" ] || kill "$server" 2> /dev/null || true; rm -rf "$work"' EXIT
cd "$sos/sdk"
mkdir "$work/root"
"$sos/apps/http/build.sh" "$tcc" -O2 "$work"

# The package's source has every file it is made from.
source=" $(sed -n 's/^source: //p' "$sos/apps/http/PKG.in") "
(cd "$sos" && gcc -MM -DSOS_PROGRAM -DSOS_HAVE_FILES=0 -DSOS_BOARD_PLUS2=1 -Iapps/http -I. -Isrc apps/http/{host,conn}.c src/net/{http,http_msg}.c \
    src/shell/termtext.c src/time/{tzshow,tzrule,timeconv}.c) | grep -o 'src/[^ ]*' | sort -u | while read -r file; do
    [[ $source == *" $file "* ]] || { echo "http: PKG.in's source has no $file"; exit 1; }
done

python3 -I "$sos/apps/http/tests/server.py" "$work/port" & server=$!
for _ in $(seq 100); do [ -e "$work/port" ] && break; sleep 0.05; done

# run <name> <status> <argument>...: its output in $work/<name>.out, its messages in .err. In the background: the runs don't depend on each other.
names=()
run() {
    local name=$1 want=$2
    shift 2
    names+=("$name")
    {
        status=0
        NET=${net-$(cat "$work/port")} "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/http" "$@" > "$work/$name.out" 2> "$work/$name.err" \
            < /dev/null || status=$?
        [ "$status" = "$want" ] || echo "http $*: ended with $status, not $want" > "$work/$name.bad"
    } &
    pids+=($!)
}
pids=()
run get 0 get https://a/hello
run head 0 head https://a/hello
run post 0 post https://a/echo '{"a":  1}' two
run usage 1 put https://a/hello
run long 0 get https://a/long
run chunks 0 get https://a/chunks
run cut 1 get https://a/cut
run size 1 get https://a/size
run terminal 0 get https://a/terminal
run away 0 head https://a/away
run wide 0 head https://a/wide
run headers 1 get https://a/headers
net=1 NET_ERROR="no root" NET_ISSUER="/CN=R" run root 1 get https://a/hello
for pid in "${pids[@]}"; do wait "$pid"; done
bad() { echo "http: $1:"; cat "$work/$2".*; exit 1; }
for name in "${names[@]}"; do [ ! -e "$work/$name.bad" ] || bad "$name" "$name"; done
# A command behind it, or a file, is told when the output isn't all there should have been. That it isn't told after a success
# shows tests/test_http_cmd.c: the emulator says it only of a run that failed.
for name in "${names[@]}"; do
    case $name in usage | cut | size | headers | root) told=1 ;; *) told=0 ;; esac
    [ "$(grep -c '^its output is cut$' "$work/$name.err")" = "$told" ] || bad "$name: not told that the output is cut, or told wrongly" "$name"
done
out() { printf %b "$2" | cmp -s - "$work/$1.out" || bad "$1: another output" "$1"; }
has() { grep -qF -- "$2" "$work/$1.err" || bad "$1: no '$2'" "$1"; }
out get 'hello\n'
has get 'HTTP/1.1 200 OK'; has get '--- 200, 6 bytes, '
out head 'HTTP/1.1 200 OK\ncontent-length: 6\nx-some: thing\n'
out post '{"a":  1} two'
out usage ''; has usage 'usage: http get|head <url> | http post <url> <text>'
seq -f 'line %g of a long answer' 0 7999 > "$work/want"
for name in long chunks; do cmp "$work/want" "$work/$name.out" || bad "$name: another output" "$name"; done
out cut 'hello'; has cut 'http: connection closed before the response ended'
out size ''; has size 'http: bad response: bad Content-Length'
out terminal 'a.[31mb.c\n'
out away 'HTTP/1.1 302 Found\nlocation: http://evil.example/\ncontent-length: 0\n'
out wide 'HTTP/1.1 200 OK\nx-last: 2\n'; has wide '(1 more header line(s) left out: too long to keep)'
out headers ''; has headers 'http: bad response: response headers too long'
out root ''; has root 'http: no trusted root for /CN=R'; has root "run 'tls roots add a' as root"
echo "http: passed ($(stat -c %s "$work/http") bytes)"
