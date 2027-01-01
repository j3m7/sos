#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# reader.sh <compiler's directory>: the reader, in the emulator ($PYTHON has the `unicorn` package), over mail
# that server.py gave: what each key shows, and what it makes of the files. A folder and its changes in every case are
# tests/test_mail_app_box.c's.
set -euo pipefail
levels=(-O2)            # -O0 only leaves out what our compiler does for speed
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: reader.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/mail
cd "$sos/sdk"
mem=$((1184 << 10))            # with its code, which the emulator counts: the heap is as on a board (build.sh)
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
work=$(mktemp -d)
server=
trap '[ -z "$server" ] || kill "$server" 2> /dev/null || true; rm -rf "$work"' EXIT

# reads <status> <keys> <words...>: what is shown is in $at/out
reads() {
    local wanted=$1 status=0 keys=$2
    shift 2
    MEM=$mem KEYS=$keys timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" "$at/root" "out/mail-read$level" "$@" > "$at/out" 2>&1 || status=$?
    [ "$status" = "$wanted" ] || { echo "$level: mail $*: ended with $status, not $wanted"; cat "$at/out"; exit 1; }
}
has() { grep -qF -- "$1" "$at/out" || { echo "$level: no '$1' in:"; cat "$at/out"; exit 1; }; }
hasnt() { ! grep -qF -- "$1" "$at/out" || { echo "$level: there is '$1' in:"; cat "$at/out"; exit 1; }; }
file() { [ -e "$cur/$1" ] || { echo "$level: no file $1:"; ls "$cur"; exit 1; }; }

for level in "${levels[@]}"; do
    at=$work/$level
    mail=$at/root/var/mail/$(id -u)
    cur=$mail/work/cur
    mkdir -p "$mail/_accounts"
    "$app/build.sh" "$tcc" "$level" "out/mail-read$level"
    reads 1 "q"
    has "there is no account"
    printf 'imap = mail.example\nuser = ann\n' > "$mail/_accounts/work"
    reads 0 "80x8 show q"
    has "not synced yet: $ syncs"
    python3 -I "$app/tests/server.py" "$at/port" "$at/log" AGFubgBzM2NyZXQ= 20 & server=$!
    for _ in $(seq 100); do [ -e "$at/port" ] && break; sleep 0.05; done
    NET=$(cat "$at/port") SECRETS="work=s3cret" MEM=$mem "${PYTHON:-python3}" tools/run.py "$sos" "$at/root" "out/mail-read$level" sync work > /dev/null
    kill "$server"
    wait "$server" 2> /dev/null || true
    server=

    # The rows: not read, in UTC; narrower without the date.
    reads 0 "80x8 marks q" read work
    has "<9>N    Dec 28 18:20 Jürgen               number 20"
    has "20 unread | 1/20"
    reads 0 "40x8 show q"
    has "N    Jürgen      number 20"
    # Read: it isn't new any more. On to the next, back again, and past the first.
    reads 0 "80x24 enter show J show K K show q"
    has "This is message 20."
    has "This is message 19."
    has "no earlier messages"
    file 20.77.sos:2,S
    file 19.77.sos:2,S
    file 18.77.sos:2,
    # From the message: deleted, which a sync does; the next is under the cursor. A deleted one isn't opened or changed.
    reads 0 "80x8 down*2 enter d show up enter show F u show q"
    file 18.77.sos:2,S
    has "   D Dec 28 18:18"
    has "deleted: u undeletes"
    # Flags, both ways, and the next unread one.
    reads 0 "80x8 F N down F F tab F show q"
    file 20.77.sos:2,F
    file 19.77.sos:2,S
    file 17.77.sos:2,F
    has "NF   Dec 28 18:17"
    reads 0 "80x8 u show q"
    has "that message isn't deleted or moved"
    reads 0 "80x8 ; d show q"
    has "nothing is tagged: t tags"
    # Tagged: flagged and back, as one; deleted and back, with one that isn't; a key that isn't for them; all and none.
    reads 0 "80x8 t t ; F show ; F show down*3 t ; d show home u down*2 ; u show ; h show home F q"
    has "N   *Dec 28 18:20"
    has "NF  *Dec 28 18:20"
    has "2 marked"
    has "2 unmarked"
    has "3 deleted"
    has "2 undeleted, 1 skipped: not deleted or moved"
    has "; works with d u s N F"
    reads 0 "80x8 T show T show q"
    has "20 tagged"
    has "18 unread"
    # One with two files among the tagged is left, and the older one is done all the same.
    cp "$cur/15.77.sos:2," "$cur/15.77.sos:2,F"
    reads 0 "80x8 down*4 t t t ; N show ; N show q"
    has "2 marked, 1 skipped: two files, $ first"
    has "2 unmarked, 1 skipped: two files"
    rm "$cur/15.77.sos:2,F"
    # The limit: a sender and a number, flags, tags under it, one that nothing matches, one that is wrong, none.
    reads 0 "80x8 l ~ s space 1 7 enter show q"
    has "1 of 20"
    reads 0 "80x8 l ~ s space 1 7 enter N N show t l backspace*5 ~ T enter down show l backspace*2 n o n e enter show l backspace*2 ~ x enter show down l backspace*2 enter show q"
    has "limit: ~s 17"
    has "a limit is text"
    has "no message matches"
    has "1 tagged, limit: ~T"
    has "1 tagged | 4/20"
    reads 0 "80x8 l ~ N enter enter J q show l enter show l backspace*2 enter home N down*3 N show q"
    has "limit: ~N | 2/18"
    has "16 of 20"
    has "18 unread"
    file 20.77.sos:2,F
    # A message whose text is larger than the memory: its start.
    cp "$cur/1.77.sos:2," "$at/first"
    { printf 'Subject: large\nContent-Type: text/plain; charset=iso-8859-1\nContent-Transfer-Encoding: 8bit\n\n'
      head -c 1500000 /dev/zero | tr '\0' '\351' | fold -b -w 70; } > "$cur/1.77.sos:2,"
    reads 0 "80x8 end enter show q q"
    has "only its start"
    has "Subject: large"
    mv "$at/first" "$cur/1.77.sos:2,S"
    # What another program set stays.
    mv "$cur/16.77.sos:2," "$cur/16.77.sos:2,R"
    reads 0 "80x8 down*4 enter q show q"
    file 16.77.sos:2,RS
    has "  A  Dec 28 18:16"
    # The keys' page, from the list and from a message; a search.
    reads 0 "80x24 h show q enter h q show / 1 2 enter q / n u m b e r space 3 enter show q"
    has "In the list of messages"
    has "Subject: number 20"
    has " 18/20"
    # With the server: new mail, a change here sent, one there taken; then a stop, a wrong password and no server.
    touch "$at/port2.inbox"
    python3 -I "$app/tests/server.py" "$at/port2" "$at/log2" AGFubgBzM2NyZXQ= 22 & server=$!
    for _ in $(seq 100); do [ -e "$at/port2" ] && break; sleep 0.05; done
    online() {
        local keys=$1 secret=$2 status=0
        NET=$(cat "$at/port2") SECRETS="work=$secret" MEM=$mem KEYS=$keys timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" \
            "$at/root" "out/mail-read$level" read work > "$at/out" 2>&1 || status=$?
        [ "$status" = 0 ] || { echo "$level: online: ended with $status"; cat "$at/out"; exit 1; }
    }
    online '80x8 $ ?INBOX:_22 show home $ ?INBOX:_22_on_the_server_( show q' s3cret
    has "number 22"
    has "INBOX: 22 on the server, 2 new"
    has "flags sent"
    file 22.77.sos:2,
    grep -q 'STORE 17.*Flagged' "$at/log2" || { echo "$level: the flag wasn't sent"; cat "$at/log2"; exit 1; }
    [ -s "$mail/_state/work/server-folders" ] && grep -q ' Entw&APw-rfe$' "$mail/_state/work/server-folders"
    # The folders: one opened that isn't here yet, and synced; a message moved there, which the next sync does; a move taken back.
    online '80x9 c ?17____22__INBOX ?1__Sent show q q' s3cret
    has "not synced  Entwürfe"
    has "Trash  (trash)"
    online '80x9 / 2 1 enter ?2/22 s / W o r k enter show enter show s show q q' s3cret
    has "move to"
    has "N  M Dec 28 18:21"
    online '80x9 $ ?1_moved show c / W o r k enter ?5/5 enter show $ ?Work:_1 show enter show q c ?1__Work show q q' s3cret
    has "not synced yet: $ syncs"
    has "work Work"
    has "This is message 21."
    has "           1  Work"
    grep -q 'MOVE 21 "*Work' "$at/log2" || { echo "$level: not moved"; grep MOVE "$at/log2"; exit 1; }
    online '80x9 s / W o r k enter ?3/5 enter up show u show s enter up u s home enter show q' s3cret
    has "moved: u takes it back"
    has "that's the open folder"
    [ -z "$(ls "$mail/_state/work/requests")" ] || { echo "$level: a request is left"; exit 1; }
    # Two tagged and moved, under a limit that hides one of them; the sync does both, and what matches is there again.
    online '80x9 / 1 0 enter ?number_10 t t l ~ s space 1 0 enter ?1_of show ; s / W o r k enter ?3/5 enter ?2_to_be show $ ?2_moved show l backspace*5 enter show q' s3cret
    has "2 to be moved"
    has "2 moved"
    for m in 9 10; do
        grep -qE "MOVE ([0-9]+,)*$m(,[0-9]+)* " "$at/log2" || { echo "$level: $m not moved"; grep MOVE "$at/log2"; cat "$at/out"; exit 1; }
    done
    # In Trash a delete is for good: it asks, a no leaves the message, and after a yes the sync removes this one there.
    online '80x9 end d $ ?1_deleted show c / T r a s h enter ?5/5 enter ?not_synced_yet $ ?Trash:_1 show d ?for_good show n show q' s3cret
    has "delete it for good? (y/N)"
    [ "$(find "$mail/work/.Trash/cur" -type f -name '*T*' | wc -l)" = 0 ]
    if grep -q 'EXPUNGE' "$at/log2"; then echo "$level: removed without a yes"; exit 1; fi
    online '80x9 c / T r a s h enter ?/5 enter ?1/1 d ?for_good y $ ?deleted_for_good show q' s3cret
    has "1 deleted for good"
    for said in 'UID STORE 1 +FLAGS' 'UID EXPUNGE 1$'; do
        grep -q "$said" "$at/log2" || { echo "$level: no $said"; cat "$at/log2"; exit 1; }
    done
    online '80x8 $ ?refused show N q' wrong
    has "login refused"
    file 22.77.sos:2,S
    online '80x8 $ q ?stopped show q' s3cret
    kill "$server"
    wait "$server" 2> /dev/null || true
    server=
    online '80x8 $ ?mail.example: show N q' s3cret
    file 22.77.sos:2,
    # Many folders, all here: their mail is counted one folder after another, and not between the steps of a search.
    state=$mail/_state/work
    cp "$state/server-folders" "$at/folders"
    { printf 'SOSFLD1\n'; for i in $(seq 100 289); do printf '0000 2f f%s\n' "$i"; done; } > "$state/server-folders"
    for i in $(seq 100 289); do cp "$state/INBOX.state" "$state/.f$i.state"; done
    online '80x8 c / n o n e enter ?not_found show ?0__f102 show q q' s3cret
    has "         ...  INBOX"
    has "           0  f102"
    mv "$at/folders" "$state/server-folders"
    rm "$state"/.f[12]??.state
    # Two accounts: which one has to be said. One that isn't there. No terminal.
    cp "$mail/_accounts/work" "$mail/_accounts/other"
    reads 1 "q"
    has "there are several accounts"
    reads 1 "q" read nobody
    has "there is no such account"
    status=0
    MEM=$mem "${PYTHON:-python3}" tools/run.py "$sos" "$at/root" "out/mail-read$level" read work > "$at/out" 2>&1 || status=$?
    [ $status = 1 ] && has "mail: work: "
    # Mail of the version before: left alone.
    printf 'SOSMST2\n' > "$mail/_state/work/INBOX.state"
    reads 0 "80x8 show enter N q" read work
    has "synced by another version of SOS"
    echo "$level: the reader shows the mail and changes it"
done
