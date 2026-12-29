#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# write.sh <compiler's directory>: writing in `pmail read` at -O0 and -O2, in the emulator ($PYTHON has the `unicorn` package) with
# smtp.py and server.py on this PC: a new message, a reply, one passed on, and what is on the card however it ends.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: write.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/mail
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

one() (
    level=$1 at=$work/$1 servers=()
    mail=$at/root/var/mail/$(id -u)
    trap '[ ${#servers[@]} = 0 ] || kill "${servers[@]}" 2> /dev/null || true' EXIT
    mkdir -p "$mail/_accounts"
    drafts=$mail/_drafts/work cur=$mail/work/cur
    "$app/build.sh" "$tcc" "$level" "out/pmail-write$level"
    # "\0ann@example.com\0s3cret"
    login=AGFubkBleGFtcGxlLmNvbQBzM2NyZXQ=
    python3 -I "$app/tests/server.py" "$at/imap" "$at/imap.log" $login & servers+=($!)
    python3 -I "$app/tests/smtp.py" "$at/smtp" "$at/smtp.log" $login & servers+=($!)
    for _ in $(seq 100); do [ -e "$at/imap" ] && [ -e "$at/smtp" ] && break; sleep 0.05; done
    printf '%s\n' "imap = mail.example" "smtp = mail.example" "sent = server" "user = ann@example.com" > "$mail/_accounts/work"
    pmail() {
        NET="$(cat "$at/imap") 465=$(cat "$at/smtp")" SECRETS="work=s3cret" MEM=$((6 << 19)) ZONE=PST8PDT,M3.2.0,M11.1.0 CLOCK=1798000000 timeout 60 "${PYTHON:-python3}" tools/run.py \
            "$sos" "$at/root" "out/pmail-write$level" "$@" > "$at/out" 2>&1
    }
    # keys <status> <keys>: what is shown is in $at/out
    keys() {
        local status=0
        : > "$at/smtp.log"
        KEYS="100x14 $2" pmail read work || status=$?
        [ "$status" = "$1" ] || { echo "$level: '$2' ended with $status, not $1"; cat "$at/out"; return 1; }
        if grep -aqrF -e s3cret -e "$login" "$at/root" "$at/out"; then echo "$level: the password is there"; return 1; fi
    }
    text() { sed 's/ /~/g; s/./& /g; s/~/space/g' <<< "$1"; }           # as keys
    has() { grep -qF -- "$1" "$at/out" || { echo "$level: no '$1' in:"; cat "$at/out"; return 1; }; }
    in_file() { grep -qF -- "$2" "$1" || { echo "$level: no '$2' in $1:"; cat "$1"; return 1; }; }
    is() { [ -e "$1" ] || { echo "$level: no $1:"; ls "$(dirname "$1")"; return 1; }; }
    none() { [ -z "$(ls -A "$drafts")" ] || { echo "$level: there is still:"; ls -A "$drafts"; return 1; }; }

    pmail sync work
    printf '%s\r\n' 'From: Bo <bo@example.org>' 'To: ann@example.com, Eve <eve@example.net>' 'Cc: carl@example.org' 'Subject: Lunch' \
        'Date: Mon, 28 Dec 2026 10:03:00 -0800' 'Message-ID: <lunch@example.org>' 'Content-Type: text/plain; charset=utf-8' '' \
        'Grüße, at twelve?' '> or later' > "$cur/3.77.sos:2,"

    # A new one: whom to, about what, the text; what is asked says whom it goes to.
    keys 0 "m ?Ctrl-Q_leaves show $(text bo@example.org) down*3 end $(text 'Hi there') down*2 $(text 'Some text') show ctrl-q ?Send? show y ?Sent_to_1 show q"
    has "Ctrl-Q leaves and asks whether to send"
    has "Send? y yes, e edit, l later, d discard | bo@example.org: Hi there"
    has "Sent to 1. The server says: queued as 42"
    in_file "$at/smtp.1" "Subject: Hi there"
    in_file "$at/smtp.1" "Some text"
    none

    # A reply: it isn't sent to oneself, it quotes, and the message is marked as answered, here and then on the server.
    keys 0 "r ?Bo $(text Yes) ctrl-s ?saved show ctrl-q ?Send? y ?Sent_to_1 show $ ?flags_sent show q"
    has "To: Bo <bo@example.org>"
    in_file "$at/smtp.2" "Subject: Re: Lunch"
    in_file "$at/smtp.2" "In-Reply-To: <lunch@example.org>"
    in_file "$at/smtp.2" "Yes"
    in_file "$at/smtp.log" "RCPT TO:<bo@example.org>"
    is "$cur/3.77.sos:2,R"
    in_file "$at/imap.log" 'Answered'
    none

    # To everyone, from the message; kept for later, found again, changed, then thrown away in the list.
    keys 0 "enter ?twelve g ?carl show ctrl-q ?nothing_was_written show q"
    has "there is no draft"
    none
    keys 0 "enter ?twelve g ?carl $(text Later) ctrl-q ?Send? l ?kept show m ?new_message show down enter ?Later $(text More) ctrl-q ?Send? ctrl-g ?kept show q"
    has "draft-1 kept, not sent (m shows it)"
    has "a new message"
    has "draft-1   bo@example.org +2  Re: Lunch"
    in_file "$drafts/draft-1" "MoreLater"
    is "$drafts/draft-1.re"
    pmail drafts work
    has "draft-1   bo@example.org +2  Re: Lunch"
    keys 0 "m ?new_message down d ?for_good n show d ?for_good y show q q"
    none

    # Passed on: its text, to nobody yet, so there is nothing to say yes to; then to somebody. No message is marked for it.
    keys 0 "down f ?Forwarded show $(text x) backspace ctrl-q ?not_to_be_sent show y show e ?Forwarded $(text eve@example.net) ctrl-q ?Send? y ?Sent_to_1 show q"
    has "only its text goes on, no attachments"
    has "e edit, l later, d discard | not to be sent: "
    in_file "$at/smtp.3" "Subject: Fwd: number 2"
    in_file "$at/smtp.3" "From: J=C3=BCrgen <j@example.com>"
    in_file "$at/smtp.3" "This is message 2."
    is "$cur/2.77.sos:2,"
    none

    # Refused: it stays, and so does what it answers. The question's d throws it away.
    echo bo@example.org > "$at/smtp.refuse"
    mv "$cur/3.77.sos:2,RS" "$cur/3.77.sos:2,"
    keys 0 "r ?Bo $(text No) ctrl-q ?Send? y ?not_sent show q"
    rm "$at/smtp.refuse"
    has "not sent, draft-1 kept: the server refused bo@example.org"
    is "$cur/3.77.sos:2,"
    is "$drafts/draft-1.re"
    # Another program flags the message meanwhile; and it is the message that is named, or none.
    mv "$cur/3.77.sos:2," "$cur/3.77.sos:2,F"
    keys 0 "m ?new_message down enter ?No ctrl-q ?Send? y ?Sent_to_1 q"
    is "$cur/3.77.sos:2,FR"
    mv "$cur/3.77.sos:2,FR" "$cur/3.77.sos:2,"
    keys 0 "r ?Bo $(text No) ctrl-q ?Send? l q"
    sed -i 's/^In-Reply-To: .*/In-Reply-To: <other@example.org>/' "$drafts/draft-1"
    keys 0 "m ?new_message down enter ?No ctrl-q ?Send? y ?Not_marked show q"
    has "Sent. Not marked as answered: the draft answers another message now"
    is "$cur/3.77.sos:2,"
    none
    keys 0 "r ?Bo $(text No) ctrl-q ?Send? d ?gone show q"
    has "the draft is gone"
    none

    # Ctrl-C at any moment: what was written is on the card.
    keys 130 "m $(text bo@example.org) .1300"
    in_file "$drafts/draft-1" "To: bo@example.org"
    # The card takes nothing more: that is said, leaving without it takes two keys, and what is older isn't sent.
    (until grep -qs older "$drafts/draft-1"; do sleep 0.05; done; mv "$drafts" "$drafts.away"; touch "$drafts") & servers+=($!)
    keys 0 "m ?new_message down enter ?bo $(text older) .1600 $(text newer) ?NOT_SAVED show ctrl-q ?again show ctrl-q ?kept show q"
    rm "$drafts"
    mv "$drafts.away" "$drafts"
    has "NOT SAVED: "
    has "draft-1 kept, not sent (m shows it): without the last changes"
    in_file "$drafts/draft-1" "older"
    if grep -q newer "$drafts/draft-1"; then echo "$level: it was saved"; return 1; fi
    echo "$level: messages are written, answered and passed on"
)
one -O0 & first=$!
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
