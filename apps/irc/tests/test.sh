#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: the client, in the emulator ($PYTHON has the `unicorn` package) with
# server.py on this PC, in the memory a board gives it: a login by a secret, a channel, what is said there, and leaving; logins that fail; and the saved settings.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/irc
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"

# session <name> <level> <login the server takes, or ""> <keys> <the program's words...>: its screen and what it said.
session() {
    local mem=220 at=$work/$1$2 level=$2 login=$3 keys=$4 status=0 server
    shift 4
    [[ $level == -O2 && ${SOS_SHARED-1} ]] || mem=256       # only the other is what a board gets
    python3 -I "$app/tests/server.py" "$at.port" "$at.log" ${login:+"$login"} & server=$!
    for _ in $(seq 100); do [ -e "$at.port" ] && break; sleep 0.05; done
    MEM=$((mem << 10)) NET=$(cat "$at.port") SECRETS="${secrets-irc=s3cret other=wrong old@7000=x}" KEYS="$keys" "${PYTHON:-python3}" tools/run.py "$sos" "${work_root:-$work/root}" \
        "out/irc$level" "$@" > "$at.out" 2>&1 || status=$?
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
# asked <name> <answers> <argument>...: `irc <argument>` with its home in $home; its words and status in $work/<name>.
asked() {
    local name=$1 answers=$2 status=0
    shift 2
    printf '%b' "$answers" | "${PYTHON:-python3}" tools/run.py "$sos" "$home" "out/irc$level" "$@" > "$work/$name" 2>&1 || status=$?
    echo "ended with $status" >> "$work/$name"
}
settings() {
    local level=$1 home=$work/home$1 want
    mkdir "$home"
    asked "no$level" ""
    has "no$level" "not set up"
    has "no$level" "ended with 1"
    asked "cut$level" 'irc.example\nyes\nann\n' setup
    has "cut$level" "nothing changed"
    has "cut$level" "ended with 1"
    [ -z "$(ls "$home")" ]
    # Wrong answers are asked for again.
    asked "setup$level" 'a b\nirc.example\nmaybe\n\n1\nann\nan account\nann@example\n' setup
    has "setup$level" "ended with 0"
    has "setup$level" "    secret add irc irc.example:6697"
    has "setup$level" "Then: irc"
    hasnt "setup$level" "secret remove"
    want=$'v=1\nhost=irc.example\nport=6697\ntls=yes\nnick=ann\nuser=ann@example\nsecret=irc'
    [ "$(cat "$home/irc.conf")" = "$want" ]
    [ "$(stat -c %a "$home/irc.conf")" = 600 ]
    [ "$(ls "$home")" = irc.conf ]
    asked "show$level" "" show
    has "show$level" "ann@example  secret irc"
    # Enter keeps all; then another port, and no account any more.
    asked "keep$level" '\n\n\n\n' setup
    has "keep$level" "ended with 0"
    has "keep$level" "isn't stored yet"
    [ "$(cat "$home/irc.conf")" = "$want" ]
    # A port with more zeros than there is room for, and the secret's name that is offered.
    asked "zeros$level" "irc.example:$(printf '%070d' 7001)\n\n\n\n" setup
    has "zeros$level" "    secret remove irc"
    has "zeros$level" "    secret add irc irc.example:7001"
    asked "drop$level" 'irc.example:7000\nyes\n\n-\n' setup
    has "drop$level" "ended with 0"
    asked "show$level" "" show
    has "show$level" "irc.example:7000"
    has "show$level" "account:  none"
    # Without TLS it has the other usual port, and there is no account.
    asked "plain$level" 'irc.example\nno\n\n' setup
    has "plain$level" "can read along"
    grep -q '^port=6667$' "$home/irc.conf"
    asked "forget$level" "" forget
    [ -z "$(ls "$home")" ]
    asked "forget$level" "" forget
    has "forget$level" "there were no settings"
    # The built-in client's file: all but the password.
    printf '%s%058d\n' $'v=1\nhost=irc.example\nport=6697\ntls=yes\nnick=ann\nuser=ann\nsecret=' 0 > "$home/irc.conf"
    # ... which logs in as it is, once there is a secret.
    (work_root=$home session older "$level" AGFubgBzM2NyZXQ= "?logged_in $(spell /quit)")
    has "older$level.out" "ended with 0"
    hasnt "older$level.out" "can't be carried over"
    (work_root=$home secrets="" session unstored "$level" AGFubgBzM2NyZXQ= "?nothing")
    has "unstored$level.out" "can't be carried over"
    has "unstored$level.out" "    secret add irc irc.example:6697"
    has "unstored$level.out" "ended with 1"
    # Its secret has the usual name, for the server it had.
    cp "$home/irc.conf" "$work/oldconf$level"
    asked "old$level" 'other.example\n\n\n\n' setup
    has "old$level" "    secret remove irc"
    cp "$work/oldconf$level" "$home/irc.conf"
    asked "old$level" "" forget
    has "old$level" "secret remove irc"
    cp "$work/oldconf$level" "$home/irc.conf"
    asked "old$level" "" show
    has "old$level" "ann  secret irc"
    asked "old$level" '\n\n\n\n' setup
    has "old$level" "ended with 0"
    has "old$level" "can't be carried over"
    # `irc` alone: a login with what was saved.
    (work_root=$home session saved "$level" AGFubgBzM2NyZXQ= "?logged_in $(spell /quit)")
    has "saved$level.out" "ended with 0"
    has "saved$level.log" "AUTHENTICATE AGFubgBzM2NyZXQ="
    echo "host=x" >> "$home/irc.conf"
    asked "bad$level" ""
    has "bad$level" "not in its one spelling"
    has "bad$level" "ended with 1"
}
one() {
    local l=$1
    "$app/build.sh" "$tcc" "$l" "out/irc$l"
    settings "$l" & local rest=$!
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
    has "none$l.out" "the secret \"nosuch\": there is none of that name"
    has "none$l.out" "    secret add nosuch irc.example:6697"
    has "none$l.out" "ended with 1"
    session elsewhere "$l" AGFubgBzM2NyZXQ= "?nothing" -u ann -s old -n ann irc.example
    has "elsewhere$l.out" "the secret \"old\": it isn't for this server"
    has "elsewhere$l.out" "    secret remove old"
    has "elsewhere$l.out" "    secret add old irc.example:6697"
    session plain "$l" "" "?logged_in $(spell /quit)" -p -n ann irc.example
    has "plain$l.out" "ended with 0"
    hasnt "plain$l.log" "CAP"
    # Back to the oldest line, which stays there while three more come; and a short log, which pgup leaves as it is.
    session back "$l" "" "?logged_in pgup ?logged_in pgdn $(spell '/join #sos')?red $(spell many)?line_59 $(spell later)pgup*6 ?Welcome_to .1200 ?Welcome_to ctrl-end ?late_2 $(spell /quit)" \
        -p -n ann irc.example
    has "back$l.out" "ended with 0"
    # The list: empty, then two; news comes while it is open, and Enter goes to the other one. A word is killed and put back.
    session list "$l" "" "?logged_in ctrl-o ?none_yet q ?(no_channel) $(spell '/join #sos')?red $(spell '/query zed')?_zed_| ctrl-o ?conversations home show enter ?_#sos_| \
$(spell 'later')ctrl-n ?_zed_| ctrl-o ?new show q w o r d ctrl-w ctrl-y ctrl-y enter ?you_said_wordword $(spell /quit)" -p -n ann irc.example
    has "list$l.out" "ended with 0"
    has "list$l.log" "PRIVMSG #sos later"
    has "list$l.log" "PRIVMSG zed wordword"
    # The terminal gets narrow and low with a line half typed, and wide again: the messages are wrapped anew, the line is still there.
    session size "$l" "" "?logged_in $(spell '/join #sos')?red h a l f 40x8 ?half show 100x20 ?half show enter ?you_said $(spell /quit)" -p -n ann irc.example
    has "size$l.out" "ended with 0"
    grep -qx "  that has to be wrapped a long line" "$work/size$l.out"
    grep -qx "  long line that has to be wrapped a long line that has to be wrapped" "$work/size$l.out"
    has "size$l.log" "PRIVMSG #sos half"
    # A message as long as one can be, and a line longer than the program takes (killed and put back: fewer keys).
    session long "$l" "" "?logged_in $(spell '/join #sos')?red x*84 ctrl-u ctrl-y*4 enter ?you_said ctrl-y*6 y*7 enter ?too_long ctrl-u $(spell /quit)" -p -n ann irc.example
    has "long$l.out" "ended with 0"
    has "long$l.log" "PRIVMSG #sos $(printf 'x%.0s' $(seq 336))"
    session drop "$l" "" "?logged_in $(spell '/join #sos')?red $(spell drop)?disconnected ctrl-o ?conversations q ?disconnected_| ctrl-q" -p -n ann irc.example
    has "drop$l.out" "ended with 0"
    session mute "$l" mute "?logging_in ctrl-q" -p -n ann irc.example
    has "mute$l.out" "ended with 0"
    # Ctrl-C ends it at once: logging in, with a line half typed, in the list.
    session stop1 "$l" mute "?logging_in ctrl-c" -p -n ann irc.example
    session stop2 "$l" "" "?logged_in $(spell hel) ctrl-c" -p -n ann irc.example
    session stop3 "$l" "" "?logged_in ctrl-o ?conversations ctrl-c" -p -n ann irc.example
    for i in 1 2 3; do has "stop$i$l.out" "ended with 130"; done
    local status=0
    NET=1 KEYS="?never" "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/irc$l" -n ann irc.example > "$work/refused$l" 2>&1 || status=$?
    has "refused$l" "irc.example:6697: connection refused"
    [ "$status" = 1 ]
    # A server whose root isn't known: how to trust it. The words are the firmware's.
    status=0
    local words
    words=$(sed -n '/case ASN_NO_SIGNER_E:/{n;s/.*return "\(.*\)";/\1/p}' "$sos/src/tls/tls_errtext.c")
    [ -n "$words" ]
    NET=1 NET_ERROR=$words KEYS="?never" "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/irc$l" -n ann irc.example:7000 \
        > "$work/untrusted$l" 2>&1 || status=$?
    has "untrusted$l" "irc.example:7000: $words"
    has "untrusted$l" "'tls roots add irc.example:7000' as root"
    [ "$status" = 1 ]
    hasnt "refused$l" "tls roots add"
    wait "$rest"
    echo "$l: the sessions and the settings are as they should be"
}
one -O2
