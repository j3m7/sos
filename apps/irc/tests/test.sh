#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: the client, at -O0 and -O2, in the emulator ($PYTHON has the `unicorn` package) with
# server.py on this PC: a login by a secret, a channel, what is said there, and leaving; then logins that fail.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/irc
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
source=("$sos"/src/irc/irc_{client,session,msg}.c "$sos"/src/shell/{termtext,charwidth}.c "$app/irc.c")

# session <name> <level> <login the server takes, or ""> <keys> <the program's words...>: its screen and what it said.
session() {
    local at=$work/$1$2 level=$2 login=$3 keys=$4 status=0 server
    shift 4
    python3 -I "$app/tests/server.py" "$at.port" "$at.log" ${login:+"$login"} & server=$!
    for _ in $(seq 100); do [ -e "$at.port" ] && break; sleep 0.05; done
    NET=$(cat "$at.port") SECRETS="irc=s3cret other=wrong" KEYS="$keys" "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" \
        "out/irc-app$level" "$@" > "$at.out" 2>&1 || status=$?
    kill "$server" 2> /dev/null || true
    wait "$server" 2> /dev/null || true
    echo "ended with $status" >> "$at.out"
}
has() {
    grep -qF -- "$2" "$work/$1" || { echo "$1 has no '$2':"; cat "$work/$1"; return 1; }
}
hasnt() {
    if grep -qF -- "$2" "$work/$1"; then echo "$1 has '$2':"; cat "$work/$1"; return 1; fi
}
spell() {                                       # a line as keys, and Enter
    local i
    for ((i = 0; i < ${#1}; i++)); do
        case ${1:i:1} in ' ') printf 'space ' ;; *) printf '%s ' "${1:i:1}" ;; esac
    done
    printf 'enter '
}
one() {
    local l=$1
    tools/cc.sh "$tcc" --libc "$l" "-I$sos/src" "${source[@]}" -o "out/irc-app$l"
    python3 -I tools/apart.py "out/irc-app$l" > /dev/null
    # "\0ann\0s3cret"
    session login "$l" AGFubgBzM2NyZXQ= "?logged_in $(spell '/join #sos')?red $(spell 'hallo é')?you_said $(spell /quit)" \
        -u ann -s irc -n ann irc.example
    has "login$l.out" "ended with 0"
    has "login$l.out" "<ann> hallo é"
    has "login$l.out" "<bob> you said hallo é"
    has "login$l.out" "你好 café"
    hasnt "login$l.out" $'\a'
    hasnt "login$l.out" $'\033'
    has "login$l.log" "AUTHENTICATE AGFubgBzM2NyZXQ="
    has "login$l.log" "PRIVMSG #sos :hallo é"
    has "login$l.log" "QUIT"
    session wrong "$l" AGFubgBzM2NyZXQ= "?nothing" -u ann -s other -n ann irc.example
    has "wrong$l.out" "the login name or password was refused"
    has "wrong$l.out" "ended with 1"
    session none "$l" AGFubgBzM2NyZXQ= "?nothing" -u ann -s nosuch -n ann irc.example
    has "none$l.out" "nosuch: you have no such secret"
    has "none$l.out" "ended with 1"
    session plain "$l" "" "?logged_in $(spell /quit)" -p -n ann irc.example
    has "plain$l.out" "ended with 0"
    hasnt "plain$l.log" "CAP"
    # Back to the oldest line, which stays there while three more come; and a short log, which pgup leaves as it is.
    session back "$l" "" "?logged_in pgup ?logged_in pgdn $(spell '/join #sos')?red $(spell many)?line_59 $(spell later)pgup*6 ?Welcome_to .1200 ?Welcome_to ctrl-o ?-!-_#sos ?late_2 $(spell /quit)" \
        -p -n ann irc.example
    has "back$l.out" "ended with 0"
    session drop "$l" "" "?logged_in $(spell '/join #sos')?red $(spell drop)?disconnected ctrl-o ?-!-_#sos ctrl-q" -p -n ann irc.example
    has "drop$l.out" "ended with 0"
    session mute "$l" mute "?logging_in ctrl-q" -p -n ann irc.example
    has "mute$l.out" "ended with 0"
    local status=0
    NET=1 KEYS="?never" "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/irc-app$l" -n ann irc.example > "$work/refused$l" 2>&1 || status=$?
    has "refused$l" "irc.example: connection refused"
    [ "$status" = 1 ]
    echo "$l: eight sessions as they should be"
}
one -O0 & first=$!
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
