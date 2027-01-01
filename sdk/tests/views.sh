#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# views.sh <compiler's directory>: the firmware's list, pager and editor in a program (view/view.h, tests/views.c),
# in the emulator ($PYTHON has the `unicorn` package). What each of them does is tested in tests/ of SOS; here it
# is what they show and the keys they get.
set -euo pipefail
levels=(-O2)            # -O0 only leaves out what our compiler does for speed
trap 'echo "views.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: views.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
mapfile -t files < <(view/files.sh)

# keys <words> <file> [end]: what is shown. Then `is` has the whole of it, `has` a line.
keys() {
    status=0
    KEYS=$1 timeout 60 "${PYTHON:-python3}" tools/run.py .. "$work/root" "out/views$level" "${@:2}" > "$work/out" 2>&1 || status=$?
}
is() { diff <(cat) "$work/out" || { echo "$level: another screen"; exit 1; }; }
has() { grep -qxF -- "$1" "$work/out" || { echo "$level: no line '$1':"; cat "$work/out"; exit 1; }; }

for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" "${files[@]}" tests/views.c -o "out/views$level"
    python3 -I tools/apart.py "out/views$level" > /dev/null
    seq -f 'line %g of the text' 60 > "$work/root/t"
    printf 'one\n\xc3\xa4pfel und \xe6\xbc\xa2\n\033[31mthree\n' > "$work/root/u"

    # The list: the cursor's row in reverse, every third one bold, a control character as '?', a character of two columns.
    keys "30x6 down marks q" u
    is << 'EOF'
one
<9>äpfel und 漢                  <0>
?[31mthree


<8> u                        2/3 <0>
one
äpfel und 漢
?[31mthree


 u                        2/3
(3 frames)
EOF
    # The pager over it, and the list whole again after it.
    keys "30x6 / 5 0 enter enter marks q marks q" t
    has "line 50 of the text"
    has "<8> t                      50/60 <0>"
    [ "$(grep -c '^<9>line 50 of the text *<0>$' "$work/out")" = 1 ]
    keys "30x6 enter end show q q" t
    has "line 60 of the text"
    keys "30x6 enter end show J show q q" t
    has "line 5 of the text"                                            # started again: from its first line
    [ "$(grep -c '^line 60 of the text$' "$work/out")" = 1 ]
    # No newline at its end; nothing at all.
    printf 'a\nlast' > "$work/root/e"
    keys "30x6 show q" e
    has "last"
    : > "$work/root/e"
    keys "30x6 enter e X ctrl-o ctrl-q show q" e
    has "X"
    # A match in the pager, in reverse between plain text.
    keys "30x6 enter / 4 0 enter marks q q" t
    has "line <8>40<0> of the text"
    # A page of text over it, left with q; nothing else of it stays.
    keys "30x6 h show q show q" t
    has "e edits it"
    [ "$(grep -c '^e edits it$' "$work/out")" = 1 ] && [ "$(grep -c '^line 3 of the text$' "$work/out")" = 2 ]
    for key in h "?" left enter; do                                     # each leaves it: the list is there again
        keys "30x6 h $key show q" t
        has "line 3 of the text"
        ! grep -qxF "e edits it" "$work/out" || { echo "$level: $key doesn't leave the page"; exit 1; }
    done
    # A search of more rows than one step has: its progress names the key that stops it here, and that does.
    seq 5000 > "$work/root/n"
    keys "60x6 / n o enter !show !ctrl-c show q" n
    has "searching: 64 of 5000 rows (Ctrl-C stops)"
    has "stopped"
    keys "60x6 / 4 9 9 9 enter marks q" n                # one that goes on to its match, far behind the first step
    grep -q '^<8>4999 *<0>$' "$work/out" || { echo "$level: not found: 4999"; cat "$work/out"; exit 1; }
    keys "60x6 e ctrl-r l enter L enter show ctrl-g ctrl-q ctrl-q q" t
    has "replace? Y yes, N no, A all, Ctrl-C stop"
    # In a program that Ctrl-C ends it is Ctrl-G.
    keys "60x6 / n o enter !show !ctrl-g show q" n end
    has "searching: 64 of 5000 rows (Ctrl-G stops)"
    has "stopped"
    keys "60x6 e ctrl-r l enter L enter show ctrl-g ctrl-q ctrl-q q" t end
    has "replace? Y yes, N no, A all, Ctrl-G stop"
    # A Ctrl-C that ends the program is found behind more keys than one answer has; without one all of them are typed.
    keys "60x6 [ j*100 ctrl-c ]" t end
    has "line 1 of the text"
    keys "60x6 e [ x*200 ] ctrl-o ctrl-q q" n end
    [ "$(head -1 "$work/root/n")" = "$(printf 'x%.0s' {1..200})1" ] || { echo "$level: typed at once: $(head -1 "$work/root/n")"; exit 1; }
    # A paste is drawn once for each 64 keys, not for each key, and shows what a draw for each would: also the rows that
    # the cursor has pulled along, back up too.
    paste="x*70 enter*9 up*12 y*40 backspace*3 enter*2 left*5"
    drawn=()
    for how in "$paste" "[ $paste ]"; do
        keys "60x6 e ctrl-end $how show ctrl-q ctrl-q q" n end
        drawn+=("$(sed -n 's/^(\([0-9]*\) frames)$/\1/p' "$work/out")")
        grep -v ' frames)$' "$work/out" > "$work/shown${#drawn[@]}"
    done
    diff "$work/shown1" "$work/shown2" || { echo "$level: a paste ends with another screen"; exit 1; }
    [ "${drawn[*]}" = "147 9" ] || { echo "$level: draws: ${drawn[*]}"; exit 1; }
    # A question that one of its keys opens is there before the program waits for the next.
    keys "60x6 [ j*3 / l i n ] show ctrl-g q" t end
    has "Search: lin"
    # The editor over it: typed characters past ASCII, a selection with Shift, cut and pasted, saved; the list has the new text.
    keys "30x6 e é 漢 enter ctrl-o show ctrl-q q" u
    has "saved"
    [ "$(head -2 "$work/root/u")" = $'é漢\none' ]
    keys "40x6 e shift-down shift-down marks ctrl-k ctrl-u ctrl-u ctrl-o ctrl-q q" u
    has "<8>é漢 <0>"
    [ "$(head -4 "$work/root/u")" = $'é漢\none\né漢\none' ]
    # One it doesn't take.
    head -c 131073 /dev/zero | tr '\0' x > "$work/root/b"
    keys "60x6 e show q" b
    has "too large to edit"
    # A bigger terminal, then a smaller one: every row is there, and none of before.
    keys "100x50 show 20x4 show q" t
    has "line 49 of the text"
    [ "$(grep -c '^line 1 of the text$' "$work/out")" = 3 ]
    # The biggest: a frame of 80 KB, in as many draws as it takes; and one larger than the three can use.
    row=$(printf 'x%.0s' $(seq 400))
    for ((i = 0; i < 210; i++)); do echo "$row"; done > "$work/root/w"
    keys "400x200 show q" w
    [ "$(grep -cx "$row" "$work/out")" = 398 ]
    keys "500x220 show q" w
    [ "$(grep -cx "$row" "$work/out")" = 398 ]
    # Ctrl-C leaves the pager; Ctrl-\, and without a terminal.
    keys "enter ctrl-c q" t
    [ $status = 0 ]
    keys "" t
    [ $status = 131 ]
    status=0
    env -u KEYS "${PYTHON:-python3}" tools/run.py .. "$work/root" "out/views$level" t > "$work/out" 2>&1 || status=$?
    [ $status = 1 ] && grep -q '^screen: ' "$work/out"
    echo "$level: the list, the pager and the editor show and take keys as in the firmware"
done
