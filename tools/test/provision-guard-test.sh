#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the board checks in tools/provision.sh (#478), from boards.conf: the slot of a shared
# board and its min-image, for the board named or the one listed board attached with none named,
# and a person's own take of the slot at a terminal (script(1)). Every run is a dry run (-n), but
# those with a stand-in picotool at the end, against a boards.conf, a repository, a slot directory
# and a USB device list of the test's own, so no board is needed or touched. Exits with the
# number of failed checks.
#
# Usage: tools/test/provision-guard-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
prov=$root/tools/provision.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
# Each run of provision.sh builds the tool that makes the settings: the first run's is kept and
# given to the later ones, which ask for it with the same command (cc-once.sh).
mkdir "$tmp/cc"
ln -s "$root/tools/test/cc-once.sh" "$tmp/cc-once"     # HOSTCC is words: no space in its path
export SOS_TEST_CC=${HOSTCC:-cc} SOS_TEST_CC_KEPT=$tmp/cc HOSTCC=$tmp/cc-once
bench=CCCCCCCCCCCCCCCC         # the shared board, "bench"
other=AAAAAAAAAAAAAAAA

# The repository: old -> floor -> new; HEAD stands for the tree the record is built from.
repo=$tmp/repo
git -c init.defaultBranch=main init -q "$repo"
commit() {
    # No signing: a workstation that forces it would leave the commit out (#565).
    git -C "$repo" -c user.name=t -c user.email=t@t -c commit.gpgsign=false -c tag.gpgsign=false \
        commit -q --allow-empty -m "$1" || { echo "FAIL: can't make test commit $1" >&2; exit 1; }
    git -C "$repo" rev-parse HEAD
}
old_c=$(commit old) floor_c=$(commit floor) new_c=$(commit new)
[[ -n $old_c && -n $floor_c && -n $new_c ]] || { echo "FAIL: the test repository" >&2; exit 1; }
printf '[%s]\nname = bench\nshared = yes\nmin-image = %s\nkey = %s\n' "$bench" "${floor_c:0:7}" \
    "$(printf 'e%.0s' {1..64})" > "$tmp/boards.conf"
printf 'hostname = sos-test\n' > "$tmp/provision.conf"     # nothing secret
mkdir -p "$tmp/usb-none" "$tmp/usb-bench/1-4"
echo "$bench" > "$tmp/usb-bench/1-4/serial"
export SOS_FLASH_GIT=$repo SOS_BOARDS_CONF=$tmp/boards.conf SOS_BOARD_SLOTS=$tmp/slots
export SOS_BOARD_WHO=tester SOS_USB_DEVICES=$tmp/usb-none
unset SOS_FLASH_NO_LOCK SOS_FLASH_SERIAL
"$root/tools/board/lock.sh" take --board bench --who tester --expect 5 --note t >/dev/null

# run <expected status> <text expected in the output> <description> [VAR=value...] -- [args]
run() {
    local want=$1 text=$2 what=$3 out status=0
    shift 3
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    out=$(env "${env[@]}" \
          timeout 120 "$prov" -n -w "$tmp/work" "$@" "$tmp/provision.conf" 2>&1 < /dev/null) ||
        status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        echo "FAIL: $what: status $status (wanted $want), output:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}

# The shared board named: the slot and the floor.
run 0 "slot held by tester" "named, slot held" -- -s $bench
run 0 "would load" "named, slot held: built" -- -s ${bench,,}
run 3 "held by \"tester\"" "named, someone else's slot" SOS_BOARD_WHO=other -- -s $bench
run 3 "held by \"tester\"" "named, no SOS_BOARD_WHO, no terminal" SOS_BOARD_WHO= -- -s $bench
run 0 "SLOT NOT CHECKED" "named, the override" SOS_BOARD_WHO=other SOS_FLASH_NO_LOCK=1 \
    -- -s $bench
run 3 "held by \"tester\"" "by SOS_FLASH_SERIAL" SOS_FLASH_SERIAL=$bench SOS_BOARD_WHO=other --
# Refused before anything is built.
rm -rf "$tmp/work"
run 3 "Nobody holds bench's slot" "a free slot" SOS_BOARD_SLOTS="$tmp/free" -- -s $bench
if [[ -e $tmp/work/sos-mkconfig ]]; then
    echo "FAIL: a refused run built the tool"
    failed=$((failed + 1))
fi

# The tree must contain the floor.
git -C "$repo" checkout -q "$old_c"
run 3 "which doesn't contain" "a tree older than the floor" -- -s $bench
git -C "$repo" checkout -q "$new_c"
run 0 "contains ${floor_c:0:12}" "a tree with the floor" -- -s $bench

# No board named and the shared board attached: the same checks.
run 3 "bench ($bench) is attached" "attached, someone else's slot" \
    SOS_USB_DEVICES="$tmp/usb-bench" SOS_BOARD_WHO=other --
run 0 "slot held by tester" "attached, slot held" SOS_USB_DEVICES="$tmp/usb-bench" --
run 3 "name the board" "a boards.conf, none of its boards attached" --
run 0 "would load" "no boards.conf, nothing named" SOS_BOARDS_CONF="$tmp/absent" --

# A person at a terminal with SOS_BOARD_WHO unset: told who holds it; a free slot would be
# theirs for the run (-n takes nothing).
tty() {
    local want=$1 text=$2 what=$3 out status=0 cmd
    shift 3
    cmd=$(printf '%q ' timeout 120 "$prov" -n -w "$tmp/work" "$@" "$tmp/provision.conf")
    out=$(env -u SOS_BOARD_WHO USER=pat script -qefc "$cmd" /dev/null 2>&1 < /dev/null |
          tr -d '\r') || status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        echo "FAIL: $what: status $status (wanted $want), output:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}
tty 3 "bench is held by tester" "a person, someone else's slot" -s $bench

# Another board: no checks, named; and none once the slot is free (a person: would take it).
"$root/tools/board/lock.sh" release --board bench --who tester >/dev/null
tty 0 "this takes it under pat" "a person, a free slot" -s $bench
if "$root/tools/board/lock.sh" holder --board bench >/dev/null 2>&1; then
    echo "FAIL: -n took the slot"
    failed=$((failed + 1))
fi
run 0 "would load" "another board named, free slot" -- -s $other
run 0 "would load" "the shared board attached, another named" SOS_USB_DEVICES="$tmp/usb-bench" \
    -- -s $other
run 3 "Nobody holds bench's slot" "named, free slot" -- -s $bench

# The flash size follows the board's type (board =, docs/design/board-plus2w.md §6.2): the
# settings go 9 and 3 sectors below the end: 0x103f7000 and 0x103fd000 on 4 MB, 0x10ff7000 and
# 0x10ffd000 on 16 MB.
plus=DDDDDDDDDDDDDDDD
cp "$tmp/boards.conf" "$tmp/boards-types.conf"
printf '[%s]\nname = plus\nboard = pimoroni_pico_plus2_w_rp2350\n' "$plus" >> "$tmp/boards-types.conf"
T=SOS_BOARDS_CONF=$tmp/boards-types.conf
run 0 "at 0x10ff7000 and at 0x10ffd000" "a Plus 2 W: 16 MB from its type" "$T" -- -s $plus
run 0 "pimoroni_pico_plus2_w_rp2350, 16777216 bytes" "... and says so" "$T" -- -s $plus
run 0 "at 0x10ff7000 and at 0x10ffd000" "a Plus 2 W, -f agreeing" "$T" -- -s $plus -f 16777216
run 0 "at 0x10ff7000 and at 0x10ffd000" "a Plus 2 W, -f agreeing with a leading 0 (not octal)" "$T" \
    -- -s $plus -f 016777216
run 2 "the flash size in bytes" "-f in hex: refused" "$T" -- -s $plus -f 0x1000000
run 3 "whose flash is 16777216 bytes" "a Plus 2 W, a 4 MB -f (build/'s ninja provision)" "$T" \
    -- -s $plus -f 4194304
run 0 "at 0x103f7000 and at 0x103fd000" "another board without board =: pico2_w, 4 MB" "$T" -- -s $other
run 0 "at 0x103f7000 and at 0x103fd000" "no boards.conf: the default 4 MB" SOS_BOARDS_CONF="$tmp/absent" --
run 0 "at 0x10ff7000 and at 0x10ffd000" "no boards.conf: -f as given" SOS_BOARDS_CONF="$tmp/absent" -- -f 16777216
"$root/tools/board/lock.sh" take --board bench --who tester --expect 5 --note t >/dev/null
run 3 "this board is pico2_w" "the shared board (pico2_w), a 16 MB -f" "$T" \
    -- -s $bench -f 16777216
"$root/tools/board/lock.sh" release --board bench --who tester >/dev/null
printf '[%s]\nboard = pico_w\n' "$plus" > "$tmp/boards-bad.conf"
run 1 "board: pico2_w or pimoroni_pico_plus2_w_rp2350" "a board type SOS doesn't build" \
    SOS_BOARDS_CONF="$tmp/boards-bad.conf" -- -s $plus

# roots_file: a bare name is beside the provisioning file, wherever the script is run from, and
# the hash it says is the file's.
cp "$root/tests/data/certs/root_a.pem" "$tmp/roots.pem"
printf 'hostname = sos-test\nroots_file = roots.pem\n' > "$tmp/provision.conf"
sum=$(sha256sum "$tmp/roots.pem" | cut -c1-64 | tr a-f A-F | sed 's/../&:/g; s/:$//')
run 0 "File SHA-256: $sum" "roots_file beside the file" SOS_BOARDS_CONF="$tmp/absent" --
printf 'roots_file = gone.pem\n' > "$tmp/provision.conf"
run 1 "gone.pem: No such file" "roots_file missing" SOS_BOARDS_CONF="$tmp/absent" --

# For real, with a stand-in picotool: a board that is late in BOOTSEL is waited for and loaded once
# more, and "provisioned" is said only when the load happened (tools/board/load.sh; its other cases
# are in flash-guard-test.sh). FAKE_LATE=<n>: the first n loads end with FAKE_STATUS and no load;
# FAKE_SHOWS: the board shows up in BOOTSEL then. As the real one, it restarts the board after a load
# only if the board wasn't in BOOTSEL when it began.
printf 'hostname = sos-test\n' > "$tmp/provision.conf"
mkdir -p "$tmp/bin" "$tmp/usb-late/1-4"
cat > "$tmp/bin/picotool" <<FAKE
#!/usr/bin/env bash
echo "\$*" >> "$tmp/calls"
if [[ \$(wc -l < "$tmp/calls") -le \${FAKE_LATE:-0} ]]; then
    [[ \$FAKE_STATUS -eq 0 ]] ||
        printf '%s\n' "Despite the reboot attempt, no accessible RP-series devices in BOOTSEL mode" "were found"
    [[ \${FAKE_SHOWS:-} ]] && echo 000f > "$tmp/usb-late/1-4/idProduct"
    exit "\$FAKE_STATUS"
fi
if [[ \$1 == reboot ]]; then
    [[ "\$*" == "reboot --ser $plus" ]] || exit 9
    exit "\${FAKE_REBOOT_STATUS:-0}"
fi
echo "Loading into Flash:   [====]  100%"
[[ \${FAKE_LOAD_STATUS:-0} -eq 0 ]] || exit "\$FAKE_LOAD_STATUS"
[[ \$(cat "$tmp/usb-late/1-4/idProduct") == 000f ]] ||
    printf '%s\n' "" "The device was asked to reboot back into application" "mode."
FAKE
chmod +x "$tmp/bin/picotool"
real() {        # real <expected status> <picotool's commands> <text> <description> [VAR=value...]
    local want=$1 steps=$2 text=$3 what=$4 out status=0 n got
    shift 4
    rm -f "$tmp/calls"
    echo 2e8a > "$tmp/usb-late/1-4/idVendor"
    echo "${state:-0009}" > "$tmp/usb-late/1-4/idProduct"
    echo "$plus" > "$tmp/usb-late/1-4/serial"
    out=$(env PATH="$tmp/bin:$PATH" "$T" SOS_USB_DEVICES="$tmp/usb-late" SOS_FLASH_BOOTSEL_WAIT=2 \
          SOS_FLASH_BOOTSEL_SETTLE=0 "$@" timeout 120 "$prov" -w "$tmp/work" -s $plus "$tmp/provision.conf" 2>&1 < /dev/null) ||
        status=$?
    n=$(grep -c "^load -v --ignore-partitions .*/settings.uf2 -t uf2 -f --ser $plus\$" "$tmp/calls")
    got=$(cut -d' ' -f1 "$tmp/calls" | xargs)
    if [[ $status -ne $want || $got != "$steps" || $n -ne $(grep -o load <<< "$steps" | wc -l) || $out != *"$text"* ||
          ( $want -ne 0 && $out == *"provisioned board"* ) ]]; then
        echo "FAIL: $what: status $status (wanted $want), picotool: $got (wanted $steps), output:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}
real 0 "load" "provisioned board $plus" "a load"
state=000f real 0 "load reboot" "provisioned board $plus" "a board in BOOTSEL already"
state=000f real 1 "load reboot" "was written to board $plus, but it couldn't be restarted" "a failed restart" \
    FAKE_REBOOT_STATUS=3
real 0 "load load reboot" "provisioned board $plus" "a late board" FAKE_LATE=1 FAKE_STATUS=249 FAKE_SHOWS=1
real 0 "load load reboot" "loading once more" "status 0 without a load" FAKE_LATE=1 FAKE_STATUS=0 FAKE_SHOWS=1
real 1 "load" "Nothing was written" "status 0 without a load, and never there" FAKE_LATE=1 FAKE_STATUS=0 \
    SOS_FLASH_BOOTSEL_WAIT=1
real 7 "load" "Loading into" "a load that failed half way" FAKE_LOAD_STATUS=7 FAKE_SHOWS=1

# cc-once.sh at work: the runs above asked for one tool, with one command.
if [[ $(wc -l < "$tmp/cc/built") -ne 1 ]]; then
    echo "FAIL: the tool was compiled $(wc -l < "$tmp/cc/built") times, not once"
    failed=$((failed + 1))
fi

if [[ $failed -eq 0 ]]; then
    echo "provision guard: all checks passed"
fi
exit "$failed"
