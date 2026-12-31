#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# send.sh <compiler's directory>: `mail send` at -O0 and -O2, in the emulator ($PYTHON has the `unicorn` package) with
# smtp.py and server.py on this PC: what goes out, and what becomes of the draft however it ends.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: send.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/mail
cd "$sos/sdk"
mem=$((1376 << 10))            # what a board gives it for the heap it states (build.sh)
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

one() (
    level=$1 at=$work/$1 servers=()
    mail=$at/root/var/mail/$(id -u)
    trap '[ ${#servers[@]} = 0 ] || kill "${servers[@]}" 2> /dev/null || true' EXIT
    mkdir -p "$mail/_accounts" "$mail/_drafts/work"
    draft=$mail/_drafts/work/a
    "$app/build.sh" "$tcc" "$level" "out/mail-send$level"
    # "\0ann@example.com\0s3cret"
    login=AGFubkBleGFtcGxlLmNvbQBzM2NyZXQ=
    python3 -I "$app/tests/server.py" "$at/imap" "$at/imap.log" $login & servers+=($!)
    python3 -I "$app/tests/smtp.py" "$at/smtp" "$at/smtp.log" $login & servers+=($!)
    for _ in $(seq 100); do [ -e "$at/imap" ] && [ -e "$at/smtp" ] && break; sleep 0.05; done
    # mail <status> <words...>: what it says is in $at/out; $answer is typed
    answer=yes
    typed() { echo "$answer"; }
    mail() {
        local wanted=$1 status=0
        shift
        : > "$at/smtp.log"
        : > "$at/imap.log"
        NET="$(cat "$at/imap") 465=$(cat "$at/smtp") 587=$(cat "$at/smtp") 25=1" SECRETS="work=s3cret other=wrong" MEM=$mem \
            ZONE=PST8PDT,M3.2.0,M11.1.0 "${PYTHON:-python3}" tools/run.py "$sos" "$at/root" "out/mail-send$level" "$@" > "$at/out" 2>&1 < <(typed) || status=$?
        [ "$status" = "$wanted" ] || { echo "$level: mail $*: ended with $status, not $wanted"; cat "$at/out"; return 1; }
        if grep -aqrF -e s3cret -e czNjcmV0 -e "$login" "$at/root" "$at/out"; then echo "$level: the password is there"; return 1; fi
    }
    says() { grep -qF -- "$1" "$at/out" || { echo "$level: no '$1' in:"; cat "$at/out"; return 1; }; }
    sent() { grep -qF -- "$1" "$at/smtp.log" || { echo "$level: the server didn't get '$1':"; cat "$at/smtp.log"; return 1; }; }
    has() { grep -qF -- "$1" "$at/$2" || { echo "$level: no '$1' in $2:"; cat "$at/$2"; return 1; }; }
    account() { printf '%s\n' "imap = mail.example" "user = ann@example.com" "$@" > "$mail/_accounts/work"; }
    write() { printf 'To: Bo <bo@example.org>, eve@example.net\nCc:\nBcc: carl@example.org\nSubject: %s\n\n%s\n' "$@" > "$draft"; }
    kept() { [ -e "$draft" ] && [ ! -e "$draft.maybe" ] || { echo "$level: the draft isn't as it was"; ls -l "$mail/_drafts/work"; return 1; }; }
    gone() { [ ! -e "$draft" ] && [ ! -e "$draft.maybe" ] || { echo "$level: the draft is still there"; ls -l "$mail/_drafts/work"; return 1; }; }

    back() { rm "$mail/_out/work" && mv "$mail/_out/work.away" "$mail/_out/work"; }

    account
    write Hello text
    mail 1 send work a
    says 'a line "smtp = name:port"'
    account "smtp = mail.example"
    mail 1 send work b
    says "there is no such draft"
    mail 2 send work ../a
    mail 2 send work
    printf 'To: bo\n\ntext\n' > "$draft"
    mail 1 send work a
    says "the draft: line 1: "
    [ ! -s "$at/smtp.log" ]

    echo "$draft.maybe" > "$at/smtp.mark"
    write "Grüße" $'Hallo Bo,\n.with a dot\n..and two\nfour\nfive\nsix, not shown'
    answer=y
    mail 1 send work a                                                 # anything but yes
    says "Not sent; the draft is kept."
    kept
    [ ! -s "$at/smtp.log" ]
    answer=yes
    mail 0 send work a
    says "From:    ann@example.com"
    says "To:      bo@example.org"
    says "Bcc:     carl@example.org  (not shown to the others)"
    says "Subject: Grüße"
    says "by mail.example:465"
    says "five"
    says "... (more)"
    if grep -q "six" "$at/out"; then echo "$level: more than five lines are shown"; return 1; fi
    says "Sent to 3. The server says: queued as 42"
    gone
    sent "MAIL FROM:<ann@example.com> SIZE=$(stat -c %s "$at/smtp.1")"
    sent "RCPT TO:<carl@example.org>"
    sent "QUIT"
    [ "$(grep marked "$at/smtp.log")" = marked ]                        # before it went: a cut then leaves the mark
    sent settled                                                        # and gone before anything else is waited for
    rm "$at/smtp.mark"
    has "Subject: =?UTF-8?" smtp.1
    has $'..and two\r' smtp.1
    grep -qE '^Date: .* -0[78]00' "$at/smtp.1" || { echo "$level: not the zone's time"; cat "$at/smtp.1"; return 1; }
    if grep -q carl "$at/smtp.1"; then echo "$level: the Bcc is in the message"; return 1; fi
    has 'APPEND "Sent" (\Seen)' imap.log                                # and its copy, the same bytes
    mail 0 sync work Sent
    says "Sent: 2 on the server, 2 new"
    cmp "$at/smtp.1" "$mail/work/.Sent/cur/2.77.sos:2,S"
    [ "$(ls -A "$mail/_out/work")" = send.lock ]

    write Copy "The copy can't be put into Sent."
    touch "$at/imap.full"
    mail 0 send work a
    rm "$at/imap.full"
    says "Its copy isn't in the server's Sent: Sent: "
    says "The copy is here: /var/mail/$(id -u)/_out/work/"
    gone
    cmp "$at/smtp.2" "$mail/_out/work/"*.eml
    rm "$mail/_out/work/"*.eml

    echo "$mail/_out/work" > "$at/smtp.full"                            # nor can the card keep it: then the draft does
    write Full "No room for the copy."
    touch "$at/imap.full"
    mail 0 send work a
    back
    rm "$at/imap.full"
    says "Its copy can't be kept here: "
    says "The draft stays, marked as sent maybe"
    [ -e "$draft" ] && [ -e "$draft.maybe" ]
    mail 0 send work a                                                 # it goes once the server has the copy
    back
    rm "$at/smtp.full"
    gone

    account "smtp = mail.example" "sent = server"
    write Nocopy "The server does it."
    mail 0 send work a
    gone
    [ ! -s "$at/imap.log" ]

    long=$(printf 'Grüße und %d ' $(seq 26))                            # one line: all of it is shown, or that there is more
    write Line "$long"
    mail 0 send work a
    says "$long"
    write Line "$long$long"
    mail 0 send work a
    says "$long"
    says "... (more)"
    write Between "What is shown"
    typed() { until grep -q "Send?" "$at/out"; do sleep 0.05; done; echo "and what isn't" >> "$draft"; echo yes; }
    mail 1 send work a
    says "not sent: the draft isn't what was shown any more"
    typed() { echo "$answer"; }
    kept
    [ ! -s "$at/smtp.log" ]

    write Edited "Somebody writes on while it goes."
    echo "$draft" > "$at/smtp.change"
    mail 0 send work a
    rm "$at/smtp.change"
    says "The draft was changed meanwhile"
    [ "$(tail -1 "$draft")" = "One more line." ] && [ -e "$draft.maybe" ]
    if grep -q "One more" "$at/smtp.8"; then echo "$level: that isn't what was shown"; return 1; fi
    rm "$draft.maybe"

    write Refused "One of them isn't there."
    echo eve@example.net > "$at/smtp.refuse"
    mail 1 send work a
    rm "$at/smtp.refuse"
    says "the server refused eve@example.net, so nobody got it: 550 no such person"
    kept
    sent RSET
    if grep -q DATA "$at/smtp.log"; then echo "$level: some got it"; return 1; fi
    touch "$at/smtp.no"
    mail 1 send work a
    rm "$at/smtp.no"
    says "the server refused the message: 554 it looks like spam"
    kept
    [ ! -e "$at/smtp.9" ]

    touch "$at/smtp.hangup"                                             # it went, and no answer came
    mail 1 send work a
    rm "$at/smtp.hangup"
    says "it may have been sent: it went, but the server's answer didn't come (the connection closed before the server confirmed the message)"
    [ -e "$draft" ] && [ -e "$draft.maybe" ]
    echo eve@example.net > "$at/smtp.refuse"                            # a mark from before outlives a refusal
    mail 1 send work a
    rm "$at/smtp.refuse"
    says "This draft may have been sent already"
    [ -e "$draft" ] && [ -e "$draft.maybe" ]
    mail 0 send work a
    gone

    write Long "$(head -c 150000 /dev/zero | tr '\0' 'x' | fold -w 70)"
    mail 1 send work a
    says "larger than the server takes"
    kept
    write Quoted "$(yes 'Übergröße = 1' | head -n 3000)"
    mail 0 send work a
    gone
    "${PYTHON:-python3}" -I -c 'import email, sys
m = email.message_from_binary_file(open(sys.argv[1], "rb"))
assert m.get_payload(decode=True).decode().replace("\r\n", "\n") == "Übergröße = 1\n" * 3000' "$at/smtp.11"

    write Login "In two lines."
    touch "$at/smtp.login"
    mail 0 send work a
    rm "$at/smtp.login"
    gone
    sent "AUTH LOGIN"
    write Wrong "Another password."
    account "smtp = mail.example" "sent = server" "secret = other"
    mail 1 send work a
    says "login refused"
    kept
    account "smtp = mail.example:25" "sent = server"
    mail 1 send work a
    says "mail: not sent: connection refused"
    kept

    account "smtp = mail.example:587" "sent = server"
    touch "$at/smtp.starttls"
    mail 0 send work a
    gone
    [ "$(head -3 "$at/smtp.log" | cut -c 1-8 | tr '\n' ' ')" = "EHLO [12 STARTTLS EHLO [12 " ]
    mail 0 check work
    says "work: logged in to mail.example:587 too: it can send, as ann@example.com"
    write Clear "Not without TLS."
    for how in none early; do
        touch "$at/smtp.$how"
        mail 1 send work a
        rm "$at/smtp.$how"
        if [ $how = none ]; then says "doesn't offer TLS"; else says "before TLS began"; fi
        kept
        if grep -q -e AUTH -e ann "$at/smtp.log"; then echo "$level: it told who it is without TLS"; return 1; fi
    done
    rm "$at/smtp.starttls"

    rm "$mail/_accounts/work"
    answer=$'y\nimap.example\nann\n\nann\nann@example.com\n\n'
    mail 0 add work
    says "for none) [smtp.example]"
    says "that isn't an address"
    says "secret add work imap.example:993 smtp.example:465"
    mail 0 accounts
    says "sends by smtp.example:465 as ann@example.com"

    # The longest text it takes, 256 KB, with its message in memory. Of one in Chinese the message is three times as long:
    # that doesn't fit, and the draft stays.
    much() { python3 -c 'import sys; print("To: bo@example.org\nSubject: Much\n\n" + (sys.argv[1] + "\n") * int(sys.argv[2]), end="")' "$@" > "$draft"; }
    account "smtp = mail.example"
    answer=yes
    touch "$at/smtp.much"
    much "Grüße aus München, bis bald Grüße aus München, bis bald" 4228
    mail 0 send work a
    gone
    much "你好你好你好你好你好你好" 7081
    mail 1 send work a
    says "not enough memory"
    kept
    [ ! -s "$at/smtp.log" ]
    echo "$level: the program sends, and keeps what wasn't sent"
)
[ "$(tools/levels.sh "$tcc")" = -O2 ] || one -O0 & first=$!     # our compiler has one level
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
