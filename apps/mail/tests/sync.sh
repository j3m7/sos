#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# sync.sh <compiler's directory>: `pmail sync` at -O0 and -O2, in the emulator ($PYTHON has the `unicorn` package) with
# server.py on this PC. What a sync does in every case is tests/test_mail_app_sync.c's; this is the program around it.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: sync.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/mail
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

one() (
    level=$1 at=$work/$1 server=
    mail=$at/root/var/mail/$(id -u)
    trap '[ -z "$server" ] || kill "$server" 2> /dev/null || true' EXIT
    mkdir -p "$mail/_accounts"
    "$app/build.sh" "$tcc" "$level" "out/pmail$level"
    # "\0ann\0s3cret"
    python3 -I "$app/tests/server.py" "$at/port" "$at/log" AGFubgBzM2NyZXQ= 20 & server=$!
    for _ in $(seq 100); do [ -e "$at/port" ] && break; sleep 0.05; done
    # pmail <status> <words...>: what it says is in $at/out
    pmail() {
        local wanted=$1 status=0
        shift
        : > "$at/log"
        NET=${NET-$(cat "$at/port")} SECRETS="work=s3cret other=wrong" MEM=$((2 << 20)) "${PYTHON:-python3}" tools/run.py "$sos" "$at/root" \
            "out/pmail$level" "$@" > "$at/out" 2>&1 || status=$?
        [ "$status" = "$wanted" ] || { echo "$level: pmail $*: ended with $status, not $wanted"; cat "$at/out"; return 1; }
    }
    says() { grep -qF -- "$1" "$at/out" || { echo "$level: no '$1' in:"; cat "$at/out"; return 1; }; }
    sent() { grep -qF -- "$1" "$at/log" || { echo "$level: the server didn't get '$1':"; cat "$at/log"; return 1; }; }
    account() { printf '%s\n' "$@" > "$mail/_accounts/work"; }

    pmail 1 sync work
    says "there is no such account"
    account "imap = mail.example" "user = ann" "colour = red"
    pmail 1 sync work
    says "line 3: there is no such setting"
    account "imap = mail.example" "user = ann"
    pmail 0 sync work
    says "INBOX: 20 on the server, 20 new"
    says "Sent: 1 on the server, 1 new"
    [ "$(find "$mail/work/cur" -type f | wc -l)" = 20 ]
    grep -q "Subject: number 7" "$mail/work/cur/7.77.sos:2,"
    [ "$(stat -c %s "$mail/_state/work/INBOX.idx")" = $((32 + 20 * 176)) ]
    grep -q "Jürgen" "$mail/_state/work/INBOX.idx"
    if grep -aqr s3cret "$at/root"; then echo "$level: the password is on the card"; return 1; fi

    mv "$mail/work/cur/7.77.sos:2," "$mail/work/cur/7.77.sos:2,FS"      # what a mail program does: read and starred
    mv "$mail/work/cur/8.77.sos:2," "$mail/work/cur/8.77.sos:2,T"       # and deleted
    pmail 0 sync work inbox
    says "2 flags sent"
    says "1 deleted there"
    sent 'UID STORE 7 +FLAGS'
    sent 'UID MOVE 8 "Trash"'
    if grep -q '"Sent"' "$at/log"; then echo "$level: it synced Sent too"; return 1; fi
    [ "$(find "$mail/work/cur" -type f | wc -l)" = 19 ]
    pmail 0 sync work Trash
    says "Trash: 1 on the server, 1 new"
    [ -f "$mail/work/.Trash/cur/1.77.sos:2," ]
    pmail 0 sync work
    if grep -qE 'STORE|MOVE|BODY' "$at/log"; then echo "$level: not in step:"; cat "$at/log"; return 1; fi

    pmail 0 sync work Entwürfe                                          # as it is shown, not as it is sent
    says "Entwürfe: 0 on the server"
    [ -d "$mail/work/.Entwürfe/cur" ]
    touch "$at/port.old"                                                # a login in two lines
    pmail 0 sync work
    rm "$at/port.old"
    sent 'AUTHENTICATE PLAIN'
    mv "$mail/_state/work/INBOX.state" "$at/state"                      # a folder that fails is named
    mkdir "$mail/_state/work/INBOX.state"
    pmail 1 sync work
    says "pmail: INBOX: the state can't be read: "
    rmdir "$mail/_state/work/INBOX.state"
    mv "$at/state" "$mail/_state/work/INBOX.state"
    pmail 1 sync work Nowhere
    says "the server has no such folder"
    account "imap = mail.example" "user = ann" "secret = other"
    pmail 1 sync work
    says "login refused"
    account "imap = mail.example" "user = ann" "secret = nosuch"
    pmail 1 sync work
    says "there is none of that name: secret add"
    account "imap = mail.example" "user = ann"
    rm "$mail/work/cur/9.77.sos:2,"
    touch "$at/port.drop"
    pmail 1 sync work
    says "pmail: INBOX: "
    [ ! -e "$mail/work/cur/9.77.sos:2," ]
    [ "$(find "$mail/work/cur" -type f | wc -l)" = 18 ]
    NET=1 pmail 1 sync work
    says "mail.example: connection refused"
    pmail 2 sync ../work
    pmail 2
    echo "$level: the program syncs, and says what is wrong"
)
one -O0 & first=$!
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
