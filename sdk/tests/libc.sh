#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# libc.sh <compiler's directory>: tests/libc/check.c, plain.c, aeabi.c, dates.c, more.c, stdio.c, ends.c, numbers.c, walk.c, maths.c, sqrt.c, sqrtf-all.c and atomics.c with the PC's library and, in
# the emulator (tools/run.py; $PYTHON has the `unicorn` package), with ours. The outputs must agree.
# edges.c, ours alone, must print edges.txt; heap.c looks into the heap and grow.c goes to its end; connect.c has a connection. starts.c: constructors and destructors.
# maths.c and sqrt.c run once more there, with a model of the double-precision coprocessor (tools/dcp.py).
set -euo pipefail
levels=(-O2)            # -O0 only leaves out what our compiler does for speed
tcc=$(cd "${1:?usage: libc.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
gcc -w -funsigned-char -D_GNU_SOURCE tests/libc/check.c -o "$work/check"
mkdir -p "$work/root/var/tmp/$(id -u)"            # tmpfile()'s: the emulator's user is this one
status=0
(cd "$work/root" && USER=ann "$work/check" arg) > "$work/pc" || status=$?
[ "$status" = 3 ]
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/check.c -o "out/check$level"
    status=0
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/check$level" arg > "$work/sos$level" || status=$?
    if diff "$work/pc" "$work/sos$level" && [ "$status" = 3 ]; then
        echo "$level: $(wc -l < "$work/pc") lines agree"
    else
        echo "$level: they differ, or it ended with $status instead of 3"; failed=1
    fi
done
# The functions of string.h, ctype.h and stdlib.h without system calls, at their edges. -fno-builtin: at -O2 the
# compiler calls helpers of its own runtime for many of them.
gcc -w -O1 -fno-builtin -D_GNU_SOURCE tests/libc/plain.c -o "$work/plain"
"$work/plain" > "$work/pc"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" -fno-builtin -D_GNU_SOURCE tests/libc/plain.c -o "out/plain$level"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/plain$level" > "$work/sos$level" || true
    diff "$work/pc" "$work/sos$level" && echo "plain, $level: $(wc -l < "$work/pc") lines agree" || failed=1
done
# The functions that the compiler calls to copy and to clear.
gcc -w -O1 -fno-builtin tests/libc/aeabi.c -o "$work/aeabi"
"$work/aeabi" > "$work/pc"
tools/cc.sh "$tcc" --libc -O2 tests/libc/aeabi.c -o out/aeabi-O2
"${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/aeabi-O2 > "$work/sos" || true
# All twelve are the library's own: one that is missing would come from the compiler's library, and work too.
for lib in out/libc.a out/so/library.a; do
    [ -e "$lib" ] || continue                       # no shared library with SOS_CC_FORM=one
    n=$(readelf -sW "$lib" | grep -cE ' FUNC .* [0-9]+ __aeabi_mem(cpy|move|set|clr)[48]?$' || true)
    [ "$n" = 12 ] || { echo "$lib: $n of the 12 __aeabi_mem functions"; failed=1; }
done
diff "$work/pc" "$work/sos" && echo "aeabi: $(wc -l < "$work/pc") lines agree" || failed=1
# Atomic operations: in the emulator strex never stores, as in PSRAM. The compiler's own, which use it, are refused in a finished program.
gcc -w -O1 tests/libc/atomics.c -o "$work/atomics"
"$work/atomics" > "$work/pc"
tools/cc.sh "$tcc" --libc -w -O2 tests/libc/atomics.c -o out/atomics-O2
timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/atomics-O2 > "$work/sos" || true
diff "$work/pc" "$work/sos" && python3 -I tools/apart.py out/atomics-O2 && echo "atomics: $(wc -l < "$work/pc") lines agree" || failed=1
if [ -n "${SOS_SHARED-1}" ]; then
    tools/cc.sh "$tcc" --libc -w -O2 tests/libc/atomics.c "$tcc/thumb-libtcc1.a" -o "$work/strex"      # before the plain ones
    python3 -I tools/apart.py -only-strex "$work/strex" > "$work/said" && { echo "apart.py passes a program with strex"; failed=1; }
    grep -q ': strex at ' "$work/said" || { echo "apart.py doesn't say where strex is"; failed=1; }
fi
# Dates in zones north and south of the equator, without daylight saving time and with one that is behind, and the locale.
gcc -w -O1 -D_GNU_SOURCE tests/libc/dates.c -o "$work/dates"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/dates.c -o "out/dates$level"
    for zone in UTC0 PST8PDT,M3.2.0,M11.1.0 "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0" CET-1CEST,M3.5.0,M10.5.0/3 "<-03>3" IST-1GMT0,M10.5.0,M3.5.0/1; do
        hours=(hours)
        case $zone in IST*) hours=() ;; esac         # of the hour that is there twice glibc takes the other one here; C allows both
        TZ=$zone "$work/dates" "${hours[@]}" > "$work/pc"
        ZONE=$zone "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/dates$level" "${hours[@]}" > "$work/sos$level" || true
        diff "$work/pc" "$work/sos$level" && echo "dates, $level, $zone: $(wc -l < "$work/pc") lines agree" || failed=1
    done
done
gcc -w -std=gnu11 -O1 tests/libc/more.c -o "$work/more" -lm
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/more.c -o "out/more$level"
    for zone in UTC0 PST8PDT,M3.2.0,M11.1.0 "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0"; do
        (cd "$work/root" && TZ=$zone "$work/more") > "$work/pc"
        ZONE=$zone "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/more$level" > "$work/sos$level" || true
        diff "$work/pc" "$work/sos$level" && echo "more, $level, $zone: $(wc -l < "$work/pc") lines agree" || failed=1
    done
    # No zone, one that isn't a rule, one that is too long: UTC.
    (cd "$work/root" && TZ=UTC0 "$work/more") > "$work/pc"
    for zone in "" America/Los_Angeles "$(printf 'A%.0s' $(seq 100))"; do
        env ${zone:+"ZONE=$zone"} "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/more$level" > "$work/sos$level" || true
        diff "$work/pc" "$work/sos$level" || { echo "more, $level: '$zone' isn't UTC"; failed=1; }
    done
done
# SOS says nothing of the file opened first: the others are put aside all the same.
(cd "$work/root" && TZ=UTC0 "$work/more") > "$work/pc"
for level in "${levels[@]}"; do
    TAKEN=3 ZONE=UTC0 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/more$level" > "$work/sos$level" || true
    diff "$work/pc" "$work/sos$level" && echo "more, $level, a file that was taken over: $(wc -l < "$work/pc") lines agree" || failed=1
done
# A connection by read(), write() and close(): what is sent comes back.
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" -I../src tests/libc/connect.c -o "out/connect$level"
    rm -f "$work/port"
    timeout 60 python3 -I tests/libc/connect.py "$work/port" &
    for _ in $(seq 100); do [ -s "$work/port" ] && break; sleep 0.05; done
    said=$(NET=$(cat "$work/port") timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/connect$level") || true
    wait || true
    if [ "$said" = "6 6 hello 0 1" ]; then echo "connect, $level: read(), write() and close()"; else echo "connect, $level: $said"; failed=1; fi
done
# File numbers: which are given, and what copies share.
gcc -w -O1 tests/libc/numbers.c -o "$work/numbers"
(cd "$work/root" && ulimit -n 64 && "$work/numbers" < /dev/null && cat last) > "$work/pc"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/numbers.c -o "out/numbers$level"
    rm -f "$work/root/last"
    ("${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/numbers$level" < /dev/null && cat "$work/root/last") > "$work/sos$level" || true
    diff "$work/pc" "$work/sos$level" && echo "numbers, $level: $(wc -l < "$work/pc") lines agree" || failed=1
done
# Many of these calls, one after another.
gcc -w -O1 tests/libc/walk.c -o "$work/walk"
(cd "$work/root" && ulimit -n 64 && "$work/walk" < /dev/null) > "$work/pc"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/walk.c -o "out/walk$level"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/walk$level" < /dev/null > "$work/sos$level" || true
    if diff "$work/pc" "$work/sos$level" > "$work/differ"; then
        echo "walk, $level: $(wc -l < "$work/pc") lines agree"
    else
        echo "walk, $level:"; head -5 "$work/differ"; failed=1
    fi
done
# What only our library is asked.
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/edges.c -o "out/edges$level"
    truncate -s 3G "$work/root/big"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/edges$level" > "$work/sos$level" || true
    diff tests/libc/edges.txt "$work/sos$level" &&
        echo "edges, $level: $(wc -l < tests/libc/edges.txt) lines agree" || failed=1
done
# The heap's way to the end of its memory, in steps of some bytes and of many, with this SOS and with an older one.
tools/cc.sh "$tcc" --libc -O2 tests/libc/grow.c -o out/grow-O2
for step in 1000 65536 65537 300000 900000; do
    for old in "" 1; do
        said=$(SOS_OLD=$old "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/grow-O2 "$step" 2>&1) || true
        [ "$said" = "all of it" ] || { echo "grow $step${old:+, an older SOS}: $said"; failed=1; }
    done
done
# What it was refused goes to SOS, which has no more: the library's own count (MEM_SHOW), and the same end with an older SOS.
tools/cc.sh "$tcc" --libc -O2 examples/libc/words.c -o out/words-O2
mkdir -p "$work/root/w"
seq 1 9000 > "$work/root/w/numbers"
for old in "" 1; do
    code=0
    SOS_OLD=$old MEM_SHOW=1 MEM=$((256 << 10)) "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/words-O2 w/numbers > "$work/said" 2>&1 || code=$?
    [ "$code" = 1 ] && grep -q "out of memory" "$work/said" && [ "$(grep -c '^it was refused memory: [1-9][0-9]* bytes' "$work/said")" = "$([ -n "$old" ] && echo 0 || echo 1)" ] ||
        { echo "words, refused memory${old:+, an older SOS}: $code"; cat "$work/said"; failed=1; }
done
MEM_SHOW=1 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/words-O2 w/numbers > "$work/said" 2>&1 || { echo "words: it failed with enough memory"; failed=1; }
! grep -q "refused" "$work/said" || { echo "words: refused memory that it has"; failed=1; }
# ... and only when the program got nothing. With so much more, rounded up as SOS's line does, the same is given.
tools/cc.sh "$tcc" --libc -O2 tests/libc/refused.c -o out/refused-O2
refused() {     # <KB> <case>: its status, and how many bytes were missing, 0: none were asked for
    local code=0
    MEM_SHOW=1 MEM=$(($1 << 10)) "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/refused-O2 "$2" > "$work/said" 2>&1 || code=$?
    echo "$code $(sed -n 's/^it was refused memory: \([0-9]*\) bytes.*/\1/p' "$work/said" | grep . || echo 0)"
}
for how in large sbrk grows; do
    most=200000; if [ "$how" = grows ]; then most=60000; fi
    read -r code missing < <(refused 256 "$how")
    ((code == 1 && missing > 9000 && missing < most)) || { echo "refused, $how: $code, $missing bytes"; failed=1; }
    at=$((256 + (missing + 1023) / 1024))
    [ "$(refused $(((at + 3) / 4 * 4)) "$how")" = "0 0" ] || { echo "refused, $how: with $at KB it isn't enough"; failed=1; }
done
for how in back moved; do
    [ "$(refused 256 "$how")" = "1 0" ] || { echo "refused, $how: $(refused 256 "$how")"; failed=1; }
done
for how in huge times aligned; do
    read -r code missing < <(refused 256 "$how")
    ((code == 1 && missing > 3 << 30)) || { echo "refused, $how: $code, $missing bytes"; failed=1; }
done
# The heap, with every block looked at after each call.
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/heap.c -o "out/heap$level"
    MEM_SHOW=1 MEM=$((40 << 20)) "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/heap$level" > "$work/sos$level" 2> "$work/said" || true
    grep -q '^it says: 0 in use, 3670040 at most, heap 24[0-9]*$' "$work/said" || { echo "heap, $level: what SOS is told:"; cat "$work/said"; failed=1; }
    status=0
    grep -q '^it asked for more [1-9][0-9]* times$' "$work/said" || { echo "heap, $level: it never asked for more"; failed=1; }
    # A SOS from before SOS_CALL_HEAP_TO: the same, and no such call.
    SOS_OLD=1 MEM_SHOW=1 MEM=$((40 << 20)) "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/heap$level" > "$work/old" 2> "$work/said" || true
    if ! cmp "$work/old" "$work/sos$level" || ! grep -q '^it asked for more 0 times$' "$work/said"; then
        echo "heap, $level: with an older SOS"; cat "$work/said"; failed=1
    fi
    said=$("${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/heap$level" spoil 2>&1) || status=$?
    if [ "$said, $status" != "the heap is damaged, 134" ]; then
        echo "heap, $level: a spoiled block: $said, $status"; failed=1
    elif [ "$(tail -2 "$work/sos$level")" = $'18 MB free: right\na block freed twice: right' ]; then
        echo "heap, $level: right"
    else
        echo "heap, $level:"; tail -3 "$work/sos$level"; failed=1
    fi
done
# printf(), scanf() and the streams.
gcc -w -O1 -fno-builtin -funsigned-char tests/libc/stdio.c -lm -o "$work/stdio"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/stdio.c -o "out/stdio$level"
    for part in whole doubles texts scans streams; do
        (cd "$work/root" && "$work/stdio" "$part") > "$work/pc"
        "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/stdio$level" "$part" > "$work/sos$level" || true
        diff "$work/pc" "$work/sos$level" && echo "stdio, $level, $part: $(wc -l < "$work/pc") lines agree" || failed=1
    done
    # Root's program: its home is uid 0's, so its temporary files are in /var/tmp/0, and nowhere else.
    [ "$(id -u)" = 0 ] || mv "$work/root/var/tmp/$(id -u)" "$work/root/var/tmp/0"       # 0 in CI's container
    (cd "$work/root" && "$work/stdio" streams) > "$work/pc"
    OWNER=0 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/stdio$level" streams > "$work/sos$level" || true
    diff "$work/pc" "$work/sos$level" && echo "stdio, $level, streams as root: $(wc -l < "$work/pc") lines agree" || failed=1
    [ "$(id -u)" = 0 ] || mv "$work/root/var/tmp/0" "$work/root/var/tmp/$(id -u)"
    [ -z "$(find "$work/root/var/tmp" -type f)" ] || { echo "stdio, $level: tmpfile() left a file"; failed=1; }
done
# What is in the files when a program has ended, and on a full card.
gcc -w -D_GNU_SOURCE tests/libc/ends.c -o "$work/ends"
ln -s /dev/full "$work/root/full"
ends() {    # <part> <command...>: what it prints, its status, and the files it leaves
    local part=$1 status=0; shift
    rm -f "$work"/root/{a,b,c,d,gone,fine,pieces}
    (cd "$work/root" && "$@" "$part" 2>&1) || status=$?
    echo "$part: $status"
    (cd "$work/root" && for f in a b c d gone pieces; do [ ! -e "$f" ] || cksum "$f"; done)
}
seq -f %02g 0 99 > "$work/all"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/ends.c -o "out/ends$level"
    for part in return exit reopen closed rest attributes grow0 grow16 grow100000 grow240000 grow300000; do
        ends "$part" "$work/ends" > "$work/pc"
        ends "$part" "${PYTHON:-python3}" "$PWD/tools/run.py" "$sos" "$work/root" "$PWD/out/ends$level" > "$work/sos$level"
        diff "$work/pc" "$work/sos$level" && echo "ends, $level, $part: $(wc -l < "$work/pc") lines agree" || failed=1
    done
    # On a terminal: a line is out when it ends, stderr at once, and what asks for a line before it waits.
    (cd "$work/root" && python3 -I "$sos/sdk/tests/typed.py" Ann "$work/ends" order) > "$work/pc"
    python3 -I tests/typed.py Ann "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/ends$level" order > "$work/sos$level"
    diff "$work/pc" "$work/sos$level" && echo "ends, $level, order: $(wc -l < "$work/pc") lines agree" || failed=1
    # <what it is to say> <what is to be in the file, a command> <variables...> <how it writes>
    card() {
        local want=$1 file=$2 how=${*: -1} said
        rm -f "$work/root/pieces"
        said=$(env "${@:3:$#-3}" "${PYTHON:-python3}" tests/fullcard.py "$sos" "$work/root" "out/ends$level" "pieces-$how")
        if [ "$said" = "$want" ] && eval "$file" | cmp - "$work/root/pieces"; then return; fi
        echo "ends, $level, ${*:3}: $said, $(wc -c < "$work/root/pieces") bytes"; failed=1
    }
    # A write that failed is said once, as on the PC: by the call it happened in, and by ferror() from then on, or by fclose().
    now="ferror 1 fclose 0 errno 0" close="ferror 0 fclose -1 errno 28" fine="ferror 0 fclose 0 errno 0"
    for free in 0 50 290; do
        card "$close" "head -c $free '$work/all'" CARD_FREE=$free lines
        card "$fine" "head -c $free '$work/all'" CARD_FREE=$free rewound     # rewind() forgets it
        card "$now" "head -c $free '$work/all'" CARD_FREE=$free bytes
    done
    for how in lines rewound bytes; do card "$fine" "cat '$work/all'" CARD_FREE=300 $how; done
    card "fwrite 0 $now" "true" CARD_FREE=0 piece
    card "fwrite 299 $now" "head -c 299 '$work/all'" CARD_FREE=299 piece
    card "fwrite 0 $now" "true" CARD_FREE=0 half
    # One write fails, then there is room again: what wasn't written goes out with the next one, once.
    card "$fine" "cat '$work/all'" CARD_FREE=48 CARD_AGAIN=1 lines
    card "$now" "tail -c 299 '$work/all'" CARD_FREE=0 CARD_AGAIN=1 bytes
    card "fwrite 0 $now" "true" CARD_FREE=0 CARD_AGAIN=1 piece
    for free in 50 100; do card "fwrite 200 $fine" "cat '$work/all'" CARD_FREE=$free CARD_AGAIN=1 half; done
done
# Constructors and destructors.
gcc -w tests/libc/starts.c tests/libc/starts2.c -o "$work/starts"
tools/cc.sh "$tcc" --libc tests/libc/starts.c tests/libc/starts2.c -o out/starts
for how in return exit now early many; do
    status=0; (cd "$work/root" && USER=ann "$work/starts" "$how") > "$work/pc" || status=$?
    echo "status $status" >> "$work/pc"
    status=0; "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" out/starts "$how" > "$work/sos" || status=$?
    echo "status $status" >> "$work/sos"
    diff "$work/pc" "$work/sos" && echo "starts, $how: $(wc -l < "$work/pc") lines agree" || failed=1
done
# The math functions: the same sources with the PC's compiler, bit for bit.
mkdir "$work/inc" "$work/m"
cp libc/musl/private/fenv.h "$work/inc/"
cat > "$work/inc/pc.h" << 'END'
#define hidden __attribute__((visibility("hidden")))
#define weak_alias(old, new) extern __typeof(old) new __attribute__((weak, alias(#old)))
END
: > "$work/inc/fp_arch.h"
pc=(gcc -w -O1 -fno-builtin -ffp-contract=off "-I$work/inc" -Ilibc/include -include "$work/inc/pc.h")
for c in libc/musl/*.c libc/math_small.c; do echo "$c"; done |
    xargs -P "${JOBS:-6}" -I{} sh -c 'o=$1/$(basename "$2" .c).o; shift 2; "$@" -o "$o"' - "$work/m" {} "${pc[@]}" -c {}
"${pc[@]}" -o "$work/maths" tests/libc/maths.c "$work"/m/*.o -lm
"$work/maths" > "$work/pc"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/maths.c -o "out/maths$level"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/maths$level" > "$work/sos$level" || true
    diff "$work/pc" "$work/sos$level" && echo "maths, $level: $(wc -l < "$work/pc") lines agree" || failed=1
done
gcc -w -O1 -fno-builtin tests/libc/sqrt.c -o "$work/sqrt" -lm
"$work/sqrt" > "$work/pc-sqrt"
cp "$work/pc" "$work/pc-maths"
gcc -O1 -fno-builtin -ffp-contract=off tests/libc/sqrtf-all.c -o "$work/sqrtf" -lm
# Blocks of 4096 floats: 0 and subnormal, around 1, up to infinity and NaN, -0 and below, NaN to the end.
sqrtf_parts() { "$@" 0 4 12 && "$@" 0x3f7ff 3 12 && "$@" 0x7f7ff 2 12 && "$@" 0x80000 2 12 && "$@" 0xfffff 1 12; }
sqrtf_parts "$work/sqrtf" > "$work/pc-sqrtf"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/sqrt.c -o "out/sqrt$level"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/sqrt$level" > "$work/sos$level" || true
    diff "$work/pc-sqrt" "$work/sos$level" && echo "sqrt, $level: $(wc -l < "$work/pc-sqrt") lines agree" || failed=1
    tools/cc.sh "$tcc" --libc "$level" tests/libc/sqrtf-all.c -o "out/sqrtf$level"
    if sqrtf_parts "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/sqrtf$level" > "$work/sos$level" &&
        diff "$work/pc-sqrtf" "$work/sos$level"; then
        echo "sqrtf, $level: $(wc -l < "$work/pc-sqrtf") blocks agree"
    else
        failed=1
    fi
    for c in maths sqrt; do
        DCP=1 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/$c$level" > "$work/sos$level" 2> "$work/used" || true
        if diff "$work/pc-$c" "$work/sos$level" && grep '^[1-9][0-9]* instructions for the coprocessor$' "$work/used" > "$work/how-many"; then
            echo "$c, $level: $(wc -l < "$work/pc-$c") lines agree, $(cat "$work/how-many")"
        else
            cat "$work/used"; failed=1
        fi
        # -mno-dcp: the same numbers, and the coprocessor isn't touched, by the library either.
        tools/cc.sh "$tcc" --libc "$level" -mno-dcp "tests/libc/$c.c" -o "out/$c$level-no-dcp"
        DCP=1 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/$c$level-no-dcp" > "$work/sos$level" 2> "$work/used" || true
        if diff "$work/pc-$c" "$work/sos$level" && grep -qx '0 instructions for the coprocessor' "$work/used"; then
            echo "$c, $level, -mno-dcp: the same without the coprocessor"
        else
            cat "$work/used"; failed=1
        fi
    done
done
# The last of the two options counts; and a program without the C library has them too.
tools/cc.sh "$tcc" --libc -O2 -mno-dcp -mdcp tests/libc/sqrt.c -o "$work/last" 2> /dev/null
cmp "$work/last" out/sqrt-O2 || failed=1
echo 'int main(int n, char **v) { double d = n + 0.5; return d * d == 2.25 ? 0 : 1; }' > "$work/alone.c"
for o in -mdcp -mno-dcp; do
    tools/cc.sh "$tcc" "$o" "$work/alone.c" -o "$work/alone$o"
    DCP=1 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/alone$o" 2> "$work/used" || failed=1
    case $o:$(cat "$work/used") in
        -mdcp:[1-9]*" instructions for the coprocessor" | -mno-dcp:"0 instructions for the coprocessor") echo "without the C library, $o: $(cat "$work/used")" ;;
        *) cat "$work/used"; failed=1 ;;
    esac
done
[ -z "${failed:-}" ]
