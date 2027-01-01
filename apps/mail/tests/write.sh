#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# write.sh <compiler's directory>: writing in `mail read`, in the emulator ($PYTHON has the `unicorn` package) with
# smtp.py and server.py on this PC: a new message, a reply, one passed on, and what is on the card however it ends.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: write.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/mail
cd "$sos/sdk"
mem=$((1184 << 10))            # with its code, which the emulator counts: the heap is as on a board (build.sh)
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

one() (
    level=$1 at=$work/$1 servers=()
    mail=$at/root/var/mail/$(id -u)
    trap '[ ${#servers[@]} = 0 ] || kill "${servers[@]}" 2> /dev/null || true' EXIT
    mkdir -p "$mail/_accounts"
    drafts=$mail/_drafts/work cur=$mail/work/cur
    "$app/build.sh" "$tcc" "$level" "out/mail-write$level"
    # "\0ann@example.com\0s3cret"
    login=AGFubkBleGFtcGxlLmNvbQBzM2NyZXQ=
    python3 -I "$app/tests/server.py" "$at/imap" "$at/imap.log" $login & servers+=($!)
    python3 -I "$app/tests/smtp.py" "$at/smtp" "$at/smtp.log" $login & servers+=($!)
    for _ in $(seq 100); do [ -e "$at/imap" ] && [ -e "$at/smtp" ] && break; sleep 0.05; done
    printf '%s\n' "imap = mail.example" "smtp = mail.example" "sent = server" "user = ann@example.com" > "$mail/_accounts/work"
    mail() {
        NET="${NET-$(cat "$at/imap") 465=$(cat "$at/smtp")}" SECRETS="work=s3cret" MEM=$mem ZONE=PST8PDT,M3.2.0,M11.1.0 CLOCK=1798000000 timeout 60 "${PYTHON:-python3}" tools/run.py \
            "$sos" "$at/root" "out/mail-write$level" "$@" > "$at/out" 2>&1
    }
    # keys <status> <keys>: what is shown is in $at/out
    keys() {
        local status=0
        : > "$at/smtp.log"
        KEYS="100x14 $2" mail read work || status=$?
        [ "$status" = "$1" ] || { echo "$level: '$2' ended with $status, not $1"; cat "$at/out"; return 1; }
        if grep -aqrF -e s3cret -e "$login" "$at/root" "$at/out"; then echo "$level: the password is there"; return 1; fi
    }
    text() { sed 's/ /~/g; s/./& /g; s/~/space/g' <<< "$1"; }           # as keys
    has() { grep -qF -- "$1" "$at/out" || { echo "$level: no '$1' in:"; cat "$at/out"; return 1; }; }
    in_file() { grep -qF -- "$2" "$1" || { echo "$level: no '$2' in $1:"; cat "$1"; return 1; }; }
    is() { [ -e "$1" ] || { echo "$level: no $1:"; ls "$(dirname "$1")"; return 1; }; }
    none() { [ -z "$(ls -A "$drafts")" ] || { echo "$level: there is still:"; ls -A "$drafts"; return 1; }; }

    mail sync work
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
    keys 0 "r ?Bo $(text Yes) ctrl-s ?saved show ctrl-q ?Send? y ?Sent_to_1 show $ ?flags_sent q"
    has "To: Bo <bo@example.org>"
    in_file "$at/smtp.2" "Subject: Re: Lunch"
    in_file "$at/smtp.2" "In-Reply-To: <lunch@example.org>"
    in_file "$at/smtp.2" "Yes"
    in_file "$at/smtp.log" "RCPT TO:<bo@example.org>"
    grep -q "N A  Dec 28 10:03" <<< "$(grep -B 13 "Sent to 1" "$at/out")" || { echo "$level: the list doesn't show the answer"; cat "$at/out"; return 1; }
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
    mail drafts work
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
    keys 0 "m ?new_message down enter ?No ctrl-q ?Send? y ?Not_marked show q q"
    has "sent, but (q goes back)"
    has "Not marked as answered: the draft answers another message now"
    is "$cur/3.77.sos:2,"
    none
    keys 0 "r ?Bo $(text No) ctrl-q ?Send? d ?for_good n ?kept m ?new_message down enter ?No ctrl-q ?Send? d ?for_good y ?gone show q"
    has "the draft is gone"
    none

    # The server's last word is missing: the next question says that it may have gone.
    touch "$at/smtp.hangup"
    keys 0 "r ?Bo $(text No) ctrl-q ?Send? y ?MAYBE_SENT show q"
    rm "$at/smtp.hangup"
    has "MAYBE SENT, look into Sent first; draft-1 kept"
    is "$drafts/draft-1.maybe"
    keys 0 "m ?new_message down show enter ?No ctrl-q ?ALREADY show l ?kept q"
    has "draft-1   (maybe sent) bo@example.org"
    has "MAYBE SENT ALREADY. Again? y yes, e edit"
    # Another program writes it while it is open: only Ctrl-S replaces that, and nobody is asked about what the editor didn't show.
    writes() { (until grep -qs "$1" "$drafts/draft-1"; do sleep 0.05; done; sleep 0.1; echo "$2" >> "$drafts/draft-1") & servers+=($!); }
    writes First "by another"
    keys 0 "m ?new_message down enter ?No $(text First) .1600 $(text Second) ?another_program show ctrl-q ?again ctrl-q ?kept show q"
    has "NOT SAVED: another program changed it. Ctrl-S saves over that"
    in_file "$drafts/draft-1" "by another"
    if grep -q Second "$drafts/draft-1"; then echo "$level: it was saved over"; return 1; fi
    writes Third "once more"
    keys 0 "m ?new_message down enter ?No $(text Third) .1600 ctrl-q ?kept show q"
    has "draft-1 kept, not sent (m shows it): another program changed it"
    writes Fourth "and again"
    keys 0 "m ?new_message down enter ?No $(text Fourth) .1600 $(text Fifth) ?another_program ctrl-s ?saved ctrl-q ?ALREADY l ?kept q"
    in_file "$drafts/draft-1" "Fifth"
    if grep -q "and again" "$drafts/draft-1"; then echo "$level: Ctrl-S didn't save"; return 1; fi
    rm "$drafts"/draft-1*

    # Ctrl-C at any moment ends it: what was written is on the card, to the last key.
    keys 130 "m ?Ctrl-Q $(text bo@example.org) ctrl-c x"       # typed in one go
    in_file "$drafts/draft-1" "To: bo@example.org"
    rm "$drafts/draft-1"
    keys 130 "r ?Bo $(text kept) ctrl-q ?Send? ctrl-c"      # at a question: the draft stays
    in_file "$drafts/draft-1" "kept"
    rm "$drafts/draft-1"
    keys 130 "ctrl-c q"
    # Ctrl-\ and a lost board don't ask it: what is on the card is a second old at most.
    # Without the network the emulator's clock only passes while the program waits, for as long as it says.
    status=0
    KEYS="100x14 m $(text bo@example.org) .1300" NET='' mail read work || status=$?
    [ $status = 131 ]
    in_file "$drafts/draft-1" "To: bo@example.org"
    rm "$drafts/draft-1"
    status=0                                                            # and while the keys never stop for a second
    KEYS="100x14 m $(for _ in $(seq 13); do printf 'x .900 '; done) z" NET='' mail read work || status=$?
    [ $status = 131 ]
    in_file "$drafts/draft-1" "To: xxxxxxxxxx"
    if grep -q z "$drafts/draft-1"; then echo "$level: it saves at every key"; return 1; fi
    printf 'To: bo@example.org\nSubject: \n\n' > "$drafts/draft-1"
    # The card takes nothing more: that is said, leaving without it takes two keys, and what is older isn't sent.
    (until grep -qs older "$drafts/draft-1"; do sleep 0.05; done; mv "$drafts" "$drafts.away"; touch "$drafts") & servers+=($!)
    keys 0 "m ?new_message down enter ?bo $(text older) .1600 $(text newer) ?NOT_SAVED show ctrl-q ?again show ctrl-q ?kept show q"
    rm "$drafts"
    mv "$drafts.away" "$drafts"
    has "NOT SAVED: "
    has "draft-1 kept, not sent (m shows it): without the last changes"
    in_file "$drafts/draft-1" "older"
    if grep -q newer "$drafts/draft-1"; then echo "$level: it was saved"; return 1; fi
    # The longest that the editor holds, 128 KB, in scripts whose message is the largest, goes from the reader too, beside its list.
    much() {
        python3 -c 'import sys; h = "To: bo@example.org\nSubject: Much\n\n"; l = sys.argv[1] + "\n"; print(h + l * ((127 * 1024 - len(h)) // len(l.encode())), end="")' "$1" > "$drafts/draft-1"
        rm -f "$at"/smtp.[0-9]*
        keys 0 "m ?write: down enter ?Ctrl-Q_leaves ctrl-q ?Send? y ?Sent_to_1 show q"
        [ -n "$(find "$at" -name 'smtp.[0-9]*' -size +170000c)" ] || { echo "$level: the long draft isn't all there"; ls -l "$at"; return 1; }
        none
    }
    touch "$at/smtp.much"
    much "你好你好你好你好你好你好"
    much "Привет из Мюнхена, до скорого свидания"
    rm "$at/smtp.much"
    echo "$level: messages are written, answered and passed on"
)
one -O2
