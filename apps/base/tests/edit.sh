#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# edit.sh <compiler's directory>: `edit` in the emulator ($PYTHON has the `unicorn` package): what it opens and refuses, a save with
# each of its calls failing, and with the power cut before each. The editor's own keys are tests/test_editor.c's.
set -euo pipefail
trap 'echo "edit.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: edit.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
mkdir -p out/base
../apps/base/build.sh "$tcc" -O2 out/base
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
r=$work/root
run() { PYTHONUNBUFFERED=1 timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" "$r" out/base/edit "$@"; }
# keys <status> <keys> <file>
keys() {
    local wanted=$1 status=0
    KEYS=$2 run "${@:3}" > "$work/out" 2>&1 || status=$?
    [ "$status" = "$wanted" ] || fail "ended with $status, not $wanted"
}
fail() { echo "$1; the screen and the files:"; cat "$work/out"; ls -la "$r"; exit 1; }
has() { grep -qF -- "$1" "$work/out" || fail "no '$1'"; }
# is <file> <text> [<mode>]; files <those that are there>
is() { [ "$(cat "$r/$1")" = "$2" ] || fail "$1 has '$(cat "$r/$1")', not '$2'"; [ -z "${3-}" ] || [ "$(stat -c %a "$r/$1")" = "$3" ] || fail "the mode of $1: $(stat -c %a "$r/$1")"; }
files() { [ "$(cd "$r" && echo *)" = "$*" ] || fail "there should be: $*"; }
# A directory with x ("old", 0640) alone; then more of them: put <file> <text> <mode> <seconds from x>
fresh() { rm -rf "$r"; mkdir -p "$r"; put x old 640 0; }
put() { echo "$2" > "$r/$1"; chmod "$3" "$r/$1"; touch -d "@$((1700000000 + $4))" "$r/$1"; }
S="ctrl-s .100 show"

# A new file, one that is there, and no change.
fresh
keys 0 "h i $S ctrl-q" n
has "saved, 2 bytes"
is n hi 644
keys 0 "N $S ctrl-q" x
is x Nold 640
files n x
keys 0 "show q ctrl-q ctrl-q" x
is x Nold 640
# Refused before there is a screen.
mkdir "$r/d"
for f in d / . d/.. d/; do keys 1 "q" "$f"; has "is a directory"; done
keys 1 "q" none/
has "s a directory"
keys 1 "q" x/
keys 1 "q" "$(printf 'y%.0s' {1..250})"
has "ame too long"
head -c 131073 /dev/zero > "$r/big"
keys 1 "q" big
has "too big to edit"
head -c 131072 /dev/zero | tr '\0' 'a' > "$r/big"
keys 0 "delete $S ctrl-q" big
has "saved, 131071 bytes"
# Line ends of two bytes: the limit is the file's size with them, and what was saved at it opens again.
for ((i = 0; i < 4096; i++)); do printf '%030d\r\n' "$i"; done > "$r/big"; cp "$r/big" "$work/big"
keys 0 "N .100 show $S ctrl-q" big
has "can't grow"
[ "$(stat -c %s "$r/big")" -le 131072 ] && [ "$(grep -c $'\r$' "$r/big")" = 4096 ] || fail "big has other line ends"
keys 0 "show ctrl-q" big
rm "$r/big"; truncate -s 4294967301 "$r/big"                     # 5 bytes, in a size of 32 bits
keys 1 "q" big
has "too big to edit (4194304 KB"
rm "$r/big"
# It can't be read, or there is no memory for it: as it was, and nothing beside it.
fresh
FAIL=3:1:5 keys 1 "q" x
has "edit: x: "
head -c 120000 /dev/zero | tr '\0' 'a' > "$r/big"
MEM=131072 keys 1 "q" big
has "not enough memory"
is x old 640; files big x
status=0; run x < /dev/null > "$work/out" 2>&1 || status=$?
[ "$status" = 1 ]; has "it needs the whole screen"
status=0; run > "$work/out" 2>&1 || status=$?
[ "$status" = 2 ]; has "usage: edit <file>"
status=0; SOS_OLD=1 run n > "$work/out" 2>&1 || status=$?       # before a text is written that can't be saved
[ "$status" = 1 ]; has "this SOS is too old for it"
FAIL=24:1:22 keys 1 "q" n                                       # nor one that knows only the call's first form
has "this SOS is too old for it"

# What a save before this one left.
fresh; put x.~edit whole 600 10
keys 0 "show $S ctrl-q" x
has "a finished save wasn't renamed"; has "[modified]"
is x whole 640; files x
fresh; put x.~edit whole 600 10; rm "$r/x"
keys 0 "show $S ctrl-q" x
has "recovered from an interrupted save"
is x whole 600; files x
keys 0 "q $S ctrl-q" x
# ... looked at only: all stays as it is.
fresh; put x.~edit whole 600 10; rm "$r/x"
keys 0 "ctrl-q show ctrl-q" x
files x.~edit; is x.~edit whole 600
# An older one, or one that is somebody's: never replaced.
fresh; put x.~edit theirs 600 -10
keys 0 "show N $S ctrl-q ctrl-q" x
has ".~edit (Nov 14 22:13) is beside it, older than the file"; has "not saved: x.~edit is in the way"
is x old 640; is x.~edit theirs 600; files x x.~edit
fresh; put x.~save part 600 10
keys 0 "show N $S ctrl-q" x
has "x.~save is newer than this and may hold more"
is x Nold 640; is x.~save part 600; files x x.~save
for n in "" 2 3 4 5 6 7 8 9; do put "x.~save$n" part 600 -10; done
keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: x.~save9 is in the way"
is x Nold 640

# Somebody else changes the file meanwhile, or takes it away.
fresh
DO="echo theirs > x" keys 0 "N do $S $S ctrl-q" x
has "the file changed since it was opened"
is x Nold 640; files x
fresh
DO="echo theirs > x" keys 0 "N do $S ctrl-q ctrl-q" x
is x theirs 640; files x
fresh
DO="echo theirs > n" keys 0 "N do $S ctrl-q ctrl-q" n
has "there is a file of that name now"
is n theirs; files n x
fresh
DO="rm x" keys 0 "N do $S ctrl-q" x
is x Nold 640; files x
fresh
DO="rm x; mkdir x" keys 0 "N do $S ctrl-q ctrl-q" x
has "not saved: there is a directory of that name now"
files x
fresh
DO="chmod 604 x" keys 0 "N do $S ctrl-q" x
is x Nold 604
fresh
DO="echo mine > x.~edit" keys 0 "N do $S ctrl-q ctrl-q" x
has "not saved: x.~edit is in the way"
is x old 640; is x.~edit mine; files x x.~edit

# While a save writes: asked as well, and again for each later change.
fresh
DO="echo theirs > x" FAIL=14:1:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: the file changed just now"
is x theirs; files x                        # and nothing that the next start would take for a save
# ... between the two renames as well.
fresh
DO="echo theirs > x" FAIL=7:18:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: the file changed just now"
is x theirs; files x
fresh; put x.~edit whole 600 10             # one that held a recovered text holds one still
DO="echo theirs > x; touch -d @1700000100 x" FAIL=7:20:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: the file changed just now"
is x theirs; files x x.~edit; is x.~edit Nwhole
fresh; put x.~edit whole 600 10
DO="echo theirs > x; touch -d @1700000100 x" FAIL=7:18:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: the file changed just now"
is x theirs; files x x.~edit; is x.~edit whole 600
# Another's file of the same size and date at the file's name, at each step of giving the copy its mode: the copy never has that file's.
OTHER='mv x mine; echo bad > x; chmod 666 x; touch -r mine x'
for at in 1:2 6:3 25:1 18:1; do
    fresh
    DO='if [ -e mine ]; then stat -c %a x.~* > seen; else '"$OTHER"'; fi' FAIL="$at:do 7:18:do" keys 0 "N $S ctrl-q ctrl-q" x
    has "not saved: another file has that name now"
    is x bad 666; is mine old 640; case $at in 1:2) is seen 600 ;; *) is seen 640 ;; esac
    rm -f "$r/seen"; files mine x
done
# The mode as it is, the group's write permission too.
fresh; chmod 664 "$r/x"
keys 0 "N $S ctrl-q" x
is x Nold 664
# Before the save, or while it is opened: another file is one, whatever its size and date. Asked again it is replaced, and never gives its mode.
fresh
DO=$OTHER keys 0 "N do $S ctrl-q ctrl-q" x
has "not saved: another file has that name now"
is x bad 666; is mine old 640; files mine x
fresh
DO=$OTHER keys 0 "N do $S $S ctrl-q" x
has "saved, 5 bytes"
is x Nold 640; files mine x
fresh
DO=$OTHER FAIL=1:1:do keys 1 "N" x
has "changed while opening, try again"
is x bad 666; files mine x
# The same just after the save, and then it goes: the next save, which finds none, has the file's mode.
fresh
DO='if [ -e mine ]; then rm x; else '"$OTHER"'; fi' FAIL=7:19:do keys 0 "N $S do M $S ctrl-q" x
has "not saved: another file has that name now"
is x NMold 640; files mine x
# The answer is for the file that was asked about, and not for one that comes later.
fresh
DO='if [ -e mine ]; then mv x mine2; echo worse > x; else '"$OTHER"'; fi' FAIL=1w:1:28 keys 0 "N do $S $S do $S ctrl-q ctrl-q" x
is x worse; is mine2 bad; files mine mine2 x
# The recovered text's file, too.
EDIT='mv x.~edit mine; echo worse > x.~edit; chmod 666 x.~edit; touch -r mine x.~edit'
fresh; put x.~edit whole 600 10
DO=$EDIT keys 0 "N do $S ctrl-q ctrl-q" x
has "not saved: x.~edit is in the way"
is x old 640; is x.~edit worse 666; is mine whole 600
# ... where there is no file beside it: at each step. Nobody's text is replaced.
for at in 7:17 1:2 6:3 25:1 7:18; do
    fresh; put x.~edit whole 600 10; rm "$r/x"
    DO=$EDIT FAIL=$at:do keys 0 "N $S ctrl-q ctrl-q" x
    has "not saved: x.~edit is in the way"
    is x.~edit worse 666; is mine whole 600; files mine x.~edit
done
# One that somebody put beside the file doesn't give its mode when the file goes.
fresh; put x.~edit whole 666 10
DO="rm x" keys 0 "N do $S ctrl-q" x
is x Nwhole 640; files x
# Somebody writes the file: the text is beside it, where the next start finds it.
fresh
FAIL="1:2:16 18:2:16" keys 0 "N $S ctrl-q ctrl-q" x
has "only saved as x.~edit"
is x old 640; is x.~edit Nold 640; files x x.~edit
# A file that one may not read gives its mode all the same, and one that goes just then the mode that it had.
fresh
FAIL=1:2:13 keys 0 "N $S ctrl-q" x
is x Nold 640; files x
fresh
DO="rm x" FAIL=1:2:do keys 0 "N $S ctrl-q" x
is x Nold 640; files x
# The mode can't be given: the text stays, its owner's alone.
fresh
FAIL="25:1:5" keys 0 "N $S ctrl-q ctrl-q" x
has "only saved as x.~save: I/O error"
is x old 640; is x.~save Nold 600; files x x.~save
# The look itself fails: nothing is replaced, and nothing stays.
fresh
FAIL=7:17:5 keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: I/O error"
is x old 640; files x
# Another's file in the copy's place doesn't become the file.
fresh
DO="mv x.~save mine; echo theirs > x.~save" FAIL=18:1:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: "
is x old 640; is x.~save theirs; files mine x x.~save
fresh; put x.~edit whole 600 10             # nor the recovered text
DO="mv x.~save mine; echo theirs > x.~save" FAIL=18:1:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: "
is x old 640; is x.~edit whole 600; is x.~save theirs
fresh
DO="echo theirs > x" FAIL=14:1:do keys 0 "N $S $S do M $S ctrl-q ctrl-q" x
has "saved, 5 bytes"; has "the file changed since it was opened"
is x theirs; files x
fresh; rm "$r/x"
DO="echo theirs > x" FAIL=14:1:do keys 0 "N $S ctrl-q ctrl-q" x
is x theirs
fresh; put x.~edit whole 600 10
DO="echo mine > x.~edit" FAIL=14:1:do keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: x.~edit is in the way"
is x old; is x.~edit mine; files x x.~edit
# ... and just after its last step: not taken for ours.
fresh
DO="echo theirs > x" FAIL=7:19:do keys 0 "N $S M $S ctrl-q ctrl-q" x       # its look at the file after the rename
has "saved, 5 bytes"; has "the file changed since it was opened"
is x theirs; files x
# The copy is its owner's alone until it is whole.
fresh; chmod 644 "$r/x"
DO='stat -c %a x.~save > seen' FAIL=14:1:do keys 0 "N $S ctrl-q" x
is seen 600; is x Nold 644
# The directory goes, or comes: no word of a card.
fresh; mkdir "$r/d"; echo old > "$r/d/y"
DO="mv d e" keys 0 "N do $S ctrl-q ctrl-q" d/y
has "not saved: No such file or directory"; ! grep -q "card was" "$work/out" || fail "a card"
fresh
DO="mkdir d" keys 0 "N $S do $S ctrl-q" d/y
has "saved, 1 bytes"; is d/y N 644; ! grep -q "card was" "$work/out" || fail "a card"
# The screen fails: what was written stays beside the file.
fresh
FAIL=38:4:12 keys 1 "N e w ctrl-q ctrl-q" x
has "what you wrote is in x.~save"
is x old 640; files x x.~save; [ "$(stat -c %a "$r/x.~save")" = 600 ]; grep -qE '^Ne?w?old$' "$r/x.~save" || fail "the text is gone"
fresh; for n in "" 2 3 4 5 6 7 8 9; do put "x.~save$n" part 600 -10; done
FAIL=38:4:12 keys 1 "N e w ctrl-q ctrl-q" x
has "the text couldn't be kept: File exists"
is x.~save9 part
fresh
FAIL=38:1:12 keys 1 "ctrl-q" x
files x

# A card that is too full to replace a file: the old one goes first. And one that renames nothing: the text stays where it is.
fresh
FAIL=18:2:28 keys 0 "N $S ctrl-q" x
is x Nold 640; files x
fresh; rm "$r/x"; put x.~edit old 644 10
FAIL=18:1:28 keys 0 "N $S ctrl-q" x
is x Nold 644; files x
fresh
FAIL="18:2:5 18:3:28" keys 0 "N $S $S ctrl-q" n
is n N 644; files n x
fresh
FAIL="18:*:5" keys 0 "N $S M $S ctrl-q ctrl-q" x
has "only saved as x.~save: I/O error"; has "only saved as x.~save2"
is x old 640; files x x.~save2; is x.~save2 NMold

# An interrupted save whose text is newer than the file, and no room: the mode is the file's.
fresh; put x.~edit whole 600 10
FAIL=18:1:28 keys 0 "N $S ctrl-q" x
is x Nwhole 640; files x
# Somebody else's file in place of what was recovered: not ours to replace.
fresh; put x.~edit whole 600 10
DO="echo mine > x.~edit" keys 0 "N do $S ctrl-q ctrl-q" x
has "not saved: x.~edit is in the way"
is x old 640; is x.~edit mine
# What a failed save left is taken away, and its name comes free: the next one's stays.
fresh
DO="rm x.~save" FAIL="18:*:5" keys 0 "N $S do M $S ctrl-q ctrl-q" x
is x.~save NMold; files x x.~save
# What edit removes is its own, and not what has come to that name just then.
fresh
DO="mv x.~edit mine; echo theirs > x.~edit; echo more > x" FAIL="7:18:do" keys 0 "N $S ctrl-q ctrl-q" x
has "not saved: the file changed just now"
is x more; is x.~edit theirs; files mine x x.~edit
fresh                                       # a full card, where the file goes first
DO="mv x mine; echo theirs > x" FAIL="18:2:28 24:2:do" keys 0 "N $S ctrl-q ctrl-q" x
has "only saved as x.~edit"
is x theirs; is mine old; is x.~edit Nold
fresh                                       # ... and was written to just then
DO="echo theirs >> x" FAIL="18:2:28 24:2:do" keys 0 "N $S ctrl-q ctrl-q" x
has "only saved as x.~edit"
is x "$(printf 'old\ntheirs')"; is x.~edit Nold
# ... and nothing is removed between the last look at the file and its replacement: what comes then is seen after it.
fresh
DO="mv x mine; echo theirs > x" FAIL="18:1:5 24:2:do" keys 0 "N $S $S ctrl-q ctrl-q" x
has "not saved: another file has that name now"
is x theirs; is mine Nold; files mine x
# After another mount its own files are still its own: the left .~save goes, and a full card's .~edit too.
fresh
FAIL=18:1:5 keys 0 "N $S card $S $S ctrl-q" x
has "saved, 5 bytes"; is x Nold 640; files x
fresh; put x.~edit whole 600 10; rm "$r/x"
FAIL="18:1:28" keys 0 "N card $S $S ctrl-q" x
has "saved, 7 bytes"; is x Nwhole 600; files x
# The file goes away for a moment, just while its mode is taken: it isn't replaced, and the next Ctrl-S saves.
fresh
DO='if [ -e x ]; then mv x mine; else mv mine x; fi' FAIL="1:2:do 7:18:do" keys 0 "N $S show $S ctrl-q" x
has "only saved as x.~edit: File exists"; has "saved, 5 bytes"
is x Nold 640; files x
# Root on another user's file: it stays that user's, also when it is busy for a moment. Gone, it comes back as root's, for no more people
# than before. What somebody puts at its name doesn't get the text, nor does its owner.
root() { fresh; chmod 664 "$r/x"; THEIRS=x keys 0 "$@" x; }
root "N $S ctrl-q"
has "saved, 5 bytes"; has "theirs: x"; is x Nold 664; files x
FAIL=1:2:16 root "N $S ctrl-q ctrl-q"
has "only saved as x.~edit"; has "theirs: x"; is x old 664; is x.~edit Nold 644
FAIL=1:2:16 root "N $S $S ctrl-q"
has "saved, 5 bytes"; has "theirs: x"; is x Nold 664; files x
DO="rm x" root "N do $S ctrl-q"
has "saved, 5 bytes"; is x Nold 644; grep -qx "theirs:" "$work/out" || fail "x isn't root's"
DO="mv x mine; echo bad > x; chmod 666 x" root "N do $S $S ctrl-q"
has "another file has that name now"; has "the file is yours now, it was another user's"; has "theirs: mine"; is x Nold 644; files mine x
# A directory that comes to the name.
for at in 1:2:do 6:2:do; do
    fresh
    DO="mv x mine; mkdir x" FAIL=$at keys 0 "N $S ctrl-q ctrl-q" x
    has "not saved: Is a directory"; is mine old 640; files mine x
done
# Another card: asked once.
fresh
keys 0 "N card $S $S ctrl-q" x
has "not saved: the card was changed"; has "saved, 5 bytes"
is x Nold 640; files x
fresh
keys 0 "N card $S card $S ctrl-q ctrl-q" x
is x old 640; files x

# Each call of a save fails once, in turn: edit says so, and the next Ctrl-S saves the text, with nothing left over.
# The power goes before each change to the card: the old text or the new one is whole, under x or what the next start opens.
before() { fresh; case $1 in gone) rm "$r/x" ;; kept) rm "$r/x"; put x.~edit old 600 10 ;; esac; }
each() { # <what is there before>
    local was=$1 f cut status want=640 new=Nold g
    work=$work/$was; r=$work/root; mkdir "$work"
    case $was in gone) want=644 new=N ;; kept) want=600 ;; esac
    if [ "$was" != full ]; then
        for f in 1w:1:5 4:1:28 14:1:5 18:1:5 18:2:5 $([ "$was" = gone ] && echo 6:1:5 || echo 6:2:5) $([ "$was" = gone ] && echo 19:1:5 || echo 1:2:5 6:3:5 25:1:5); do
            before "$was"
            FAIL=$f keys 0 "N $S .100 $S ctrl-q" x
            grep -qE "not saved: |only saved as " "$work/out" || fail "nothing said"; has "saved, "
            is x "$new" $want; files x
        done
    fi
    [ "$was" != gone ] || return 0
    for ((cut = 1; ; cut++)); do
        before "$was"; f=; [ "$was" != full ] || f=18:2:28
        status=0; CUT=$cut FAIL=$f KEYS="N $S ctrl-q" run x > "$work/out" 2>&1 || status=$?
        [ "$status" != 0 ] || break
        [ "$status" = 99 ] || fail "cut $cut: ended with $status"
        for g in x x.~edit; do [ ! -e "$r/$g" ] || grep -qxE 'N?old' "$r/$g" || fail "$was, cut before change $cut: $g is part of a text"; done
        keys 0 "show ctrl-q ctrl-q" x
        grep -qE '^N?old$' "$work/out" || fail "$was, cut before change $cut: the text is gone"
    done
    [ "$cut" -ge 5 ] || fail "only $cut cuts"
}
jobs=()
for was in there gone kept full; do (each "$was") & jobs+=($!); done
for job in "${jobs[@]}"; do wait "$job"; done
echo "edit opens, saves and recovers files"
