#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the guard in tools/flash.sh: which images it accepts for which boards.conf, and the
# board checks of tools/board/boards.sh (the floor, the slot, a person's own take of a shared
# board's slot). It runs flash.sh with -n (check only), and once for real with a stand-in
# picotool, so no board is needed. The images are a few bytes built here from the block format
# (RP2350 datasheet section 5.9): one unsigned, two signed with made-up keys. Their signatures
# are made up too, so the signature check (#325) goes to a stand-in picotool that says what
# FAKE_SIG and FAKE_HASH tell it. When the real picotool is installed, it also seals a small
# image with a public development key and checks that the guard takes it, and refuses it with
# one byte of the signature changed. A terminal for "a person at the keyboard" comes from
# script(1). Exits with the number of failed checks.
#
# Usage: tools/test/flash-guard-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
flash=$root/tools/flash.sh
lock=$root/tools/board/lock.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
# Each run of flash.sh builds the tool that reads an image's key: the first run's is kept and
# given to the later ones, which ask for it with the same command (cc-once.sh).
mkdir "$tmp/cc"
ln -s "$root/tools/test/cc-once.sh" "$tmp/cc-once"     # HOSTCC is words: no space in its path
export SOS_TEST_CC=${HOSTCC:-cc} SOS_TEST_CC_KEPT=$tmp/cc HOSTCC=$tmp/cc-once

# bytes <hex digits...> : write those bytes to standard output.
bytes() {
    local hex="$*" i
    hex=${hex// /}
    for ((i = 0; i < ${#hex}; i += 2)); do
        printf '%b' "\\x${hex:i:2}"
    done
}
rep() { local i; for ((i = 0; i < $2; i++)); do printf '%s' "$1"; done; }

start="d3deffff" imagedef="42012110" end="00000000 793512ab"
# An unsigned image: one block with only the image definition.
bytes $start $imagedef "ff010000" "$end" > "$tmp/unsigned.bin"
# Signed: the same with a SIGNATURE item (0x21 words: header, 64 key bytes, 64 signature bytes).
signed() {      # signed <key byte> <file>
    bytes $start $imagedef "09210001" "$(rep "$1" 64)" "$(rep ee 64)" "ff220000" "$end" > "$2"
}
signed 11 "$tmp/key1.bin"
signed 22 "$tmp/key2.bin"
hash1=$(bytes "$(rep 11 64)" | sha256sum); hash1=${hash1%% *}
hash2=$(bytes "$(rep 22 64)" | sha256sum); hash2=${hash2%% *}
head -c 64 /dev/zero > "$tmp/zeros.bin"

# The stand-in picotool: `info <image> -b` prints the two lines the guard reads, `info <image> -l`
# the image's board (FAKE_BOARD, default pico2_w; "none": no pico_board line); `load` records
# its arguments and who held the slot of the board named "bench" at that moment, and fails
# when FAKE_LOAD_FAIL is set. FAKE_BOARD_FAIL makes only `info -l` fail.
mkdir -p "$tmp/bin"
cat > "$tmp/bin/picotool" <<FAKE
#!/usr/bin/env bash
if [[ \$1 == partition ]]; then
    [[ \${FAKE_TABLE_FAIL:-} ]] && { echo "ERROR: fake table failure" >&2; exit 1; }
    [[ \$2 == create && -r \$4 ]] && printf TABLE > "\$5"
    exit
fi
if [[ \$1 == erase || \$1 == reboot ]]; then
    echo "\$*" >> "$tmp/slot-calls"
    [[ \${FAKE_STEP_FAIL:-} == "\$1" ]] && { echo "ERROR: fake \$1 failure" >&2; exit 1; }
    exit 0
fi
if [[ \$1 == load ]]; then
    echo "\$*" >> "$tmp/slot-calls"
    cp "\$(printf '%s\n' "\$@" | grep -m1 '\.bin\$')" "$tmp/loaded.bin"
    echo "\$*" > "$tmp/load-args"
    "$lock" holder --board bench > "$tmp/load-holder" 2>/dev/null || echo free > "$tmp/load-holder"
    [[ \${FAKE_LOAD_FAIL:-} ]] && { echo "ERROR: fake load failure" >&2; exit 1; }
    # FAKE_LATE=<n>: the first n loads give up looking for the board, as picotool 2.3.1 says it;
    # with FAKE_QUIET it saw the board's firmware to the end, says nothing and reports success.
    # FAKE_SHOWS=<serial>: that one shows up in BOOTSEL 0.2 s later. This load ends only then:
    # the list in the background holds picotool's output open, which load.sh reads to its end.
    if [[ \$(grep -c '^load' "$tmp/slot-calls") -le \${FAKE_LATE:-0} ]]; then
        [[ \${FAKE_QUIET:-} ]] && FAKE_LATE_STATUS=0
        [[ \${FAKE_QUIET:-} ]] || printf '%s\n' "" "Despite the reboot attempt, no accessible RP-series devices in BOOTSEL mode" \\
            "were found with serial number X. It is possible the device is not responding."
        [[ \${FAKE_SHOWS:-} ]] && (sleep 0.2; echo "\$FAKE_SHOWS" > "$tmp/usb-late/1-4/serial"
            echo 000f > "$tmp/usb-late/1-4/idProduct") > /dev/null 2>&1 &
        exit "\${FAKE_LATE_STATUS:-249}"
    fi
    echo "Loading into Flash:   [====]  100%"
    [[ \${FAKE_BEGAN_FAIL:-} ]] && { echo "ERROR: fake failure half way"; exit 7; }
    exit 0
fi
[[ \${FAKE_FAIL:-} ]] && { echo "ERROR: fake failure" >&2; exit 1; }
if [[ \$3 == -l ]]; then
    [[ \${FAKE_BOARD_FAIL:-} ]] && { echo "ERROR: fake board failure" >&2; exit 1; }
    echo "Build Information"
    echo " sdk version:       2.3.1"
    [[ \${FAKE_BOARD:-pico2_w} == none ]] || echo " pico_board:        \${FAKE_BOARD:-pico2_w}"
    exit 0
fi
echo "Program Information"
[[ \${FAKE_HASH:-verified} == none ]] || echo " hash:          \${FAKE_HASH:-verified}"
echo " signature:     \${FAKE_SIG:-verified}"
FAKE
chmod +x "$tmp/bin/picotool"
fakepico=$tmp/bin/picotool

# The board checks (a recent enough image, the slot) run against a repository and a slot
# directory of the test's own: commits old -> floor -> new, and side, from old, which doesn't
# contain floor. The floor is floor; "tester" holds the shared board's slot.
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
git -C "$repo" checkout -q -b side "$old_c"
side_c=$(commit side)
# From new, with the settings' new format, as its file says.
git -C "$repo" checkout -q -b records "$new_c"
mkdir -p "$repo/src/core" && echo x > "$repo/src/core/setstore.c" && git -C "$repo" add src
records_c=$(commit records)
git -C "$repo" checkout -q side
git -C "$repo" -c tag.gpgsign=false tag floor-tag "$floor_c"
export SOS_FLASH_GIT=$repo SOS_BOARD_SLOTS=$tmp/slots
export SOS_BOARD_WHO=tester
unset SOS_FLASH_NO_LOCK SOS_FLASH_SPECIAL_IMAGE SOS_FLASH_KEYS SOS_FLASH_SERIAL
board=AAAAAAAAAAAAAAAA          # the board named in every run unless a run says otherwise
other=BBBBBBBBBBBBBBBB
bench=CCCCCCCCCCCCCCCC          # the shared development board, "bench"
# The USB devices attached, as /sys/bus/usb/devices shows them: none, unless a run says so
# (this machine may have a board attached).
mkdir -p "$tmp/usb-none" "$tmp/usb-bench/1-4" "$tmp/usb-bench/usb1" "$tmp/usb-other/1-4" \
    "$tmp/usb-two/1-4" "$tmp/usb-two/1-5"
echo $bench > "$tmp/usb-bench/1-4/serial"
echo 0000:02:00.0 > "$tmp/usb-bench/usb1/serial"
echo DDDDDDDDDDDDDDDD > "$tmp/usb-other/1-4/serial"
echo $bench > "$tmp/usb-two/1-4/serial"
echo $board > "$tmp/usb-two/1-5/serial"
export SOS_USB_DEVICES=$tmp/usb-none
"$lock" take --board bench --who tester --expect 5 --note t >/dev/null
# version <text> : a version string as the build puts it in an image, between NULs.
version() { printf 'SOS-COMMIT=%s\0' "$1"; }
# legacy <text>: as an image built before the marker had it, right after a byte that isn't NUL
# (the linker put it after a pointer table in #419's image).
# shellcheck disable=SC2329  # called through devimg's "${4:-version}"
legacy() { printf '\020%s\0' "$1"; }

# conf <lines...> : the boards.conf the runs use (SOS_BOARDS_CONF=$tmp/boards.conf).
conf() { printf '%s\n' "$@" > "$tmp/boards.conf"; }
C=SOS_BOARDS_CONF=$tmp/boards.conf
N=SOS_BOARDS_CONF=$tmp/absent

# check <expected status> <text expected> <description> <output> <status>
check() {
    if [[ $5 -ne $1 || $4 != *"$2"* ]]; then
        echo "FAIL: $3: status $5 (wanted $1), output:"
        echo "$4" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}

# run <expected status> <text expected in the output> <description> [VAR=value...] -- <image>
# flash.sh -n, its standard input not a terminal (as an agent runs it).
run() {
    local want=$1 text=$2 what=$3 out status=0
    shift 3
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    out=$(env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$board \
          SOS_FLASH_PICOTOOL="$fakepico" "${env[@]}" \
          "$flash" -n -w "$tmp/work" "$1" 2>&1 < /dev/null) || status=$?
    check "$want" "$text" "$what" "$out" "$status"
}

# No file: nothing is checked, anything goes, and it says so.
run 0 "flash guard: off" "no file, unsigned image" "$N" -- "$tmp/unsigned.bin"
run 0 "flash guard: off" "no file in the default place" -- "$tmp/key1.bin"
run 0 "flash guard: off" "no file and no board named" "$N" SOS_FLASH_SERIAL= -- "$tmp/key1.bin"
# An old flash-keys is said to be unread.
mkdir -p "$tmp/oldconfig/sos"
printf '%s\n' "$hash1" > "$tmp/oldconfig/sos/flash-keys"
run 0 "flash-keys (or \$SOS_FLASH_KEYS) is not read any more" "an old key list" \
    XDG_CONFIG_HOME="$tmp/oldconfig" -- "$tmp/key2.bin"

# The default place is ${XDG_CONFIG_HOME}/sos/boards.conf.
mkdir -p "$tmp/config/sos"
printf '[%s]\nkey = %s\n' "$board" "$hash1" > "$tmp/config/sos/boards.conf"
run 0 "accepted for board $board" "file in the default place" XDG_CONFIG_HOME="$tmp/config" -- "$tmp/key1.bin"
run 3 "REFUSED" "file in the default place refuses" XDG_CONFIG_HOME="$tmp/config" -- "$tmp/key2.bin"

# One key listed.
conf "[$board]" "key = $hash1"
run 0 "($hash1)" "listed key" "$C" -- "$tmp/key1.bin"
run 3 "is not signed" "unsigned image" "$C" -- "$tmp/unsigned.bin"
run 3 "$hash2" "another key: refused, its hash shown" "$C" -- "$tmp/key2.bin"
run 3 "doesn't look like a firmware image" "not an image" "$C" -- "$tmp/zeros.bin"

# Two keys, with comments, blank lines, upper case and a comment after a value.
conf "# the boards on this machine" "" "[${board,,}]   # this one" "name = mine" \
    "key = ${hash1^^}   # in use" "  key=$hash2" "#key = $hash2"
run 0 "accepted for board $board (mine)" "first of two" "$C" -- "$tmp/key1.bin"
run 0 "accepted for" "second of two" "$C" -- "$tmp/key2.bin"
run 3 "is not signed" "unsigned with two keys listed" "$C" -- "$tmp/unsigned.bin"

# A file that can't be trusted stops everything, signed or not.
conf "[$board]" "key = $hash1" "not a field"
run 1 "line 3: not a [serial] line" "a bad line" "$C" -- "$tmp/key1.bin"
conf "[$board]" "key = ${hash1:0:63}"
run 1 "key: a key hash" "a short hash" "$C" -- "$tmp/key1.bin"
conf "[$board]" "key = ${hash1}0"
run 1 "key: a key hash" "a long hash" "$C" -- "$tmp/key1.bin"
conf "[$board]" "colour = red"
run 1 "unknown field 'colour'" "an unknown field" "$C" -- "$tmp/key1.bin"
conf "key = $hash1" "[$board]"
run 1 "belongs to no board" "a field before the first section" "$C" -- "$tmp/key1.bin"
conf "[$board]" "shared = maybe"
run 1 "shared: yes or no" "a bad yes/no" "$C" -- "$tmp/key1.bin"
conf "[$board]" "key = $hash1" "[$board]"
run 1 "has a second section" "a board listed twice" "$C" -- "$tmp/key1.bin"
conf "[$board]" "name = x" "key = $hash1" "[$other]" "name = x"
run 1 "names two boards x" "two boards, one name" "$C" -- "$tmp/key1.bin"
conf "[$board]" "open = yes" "key = $hash1"
run 1 "can't be both" "open and keys" "$C" -- "$tmp/key1.bin"
conf "[$board]" "key = $hash1" "[dev-1]"
run 1 "line 3: not a [serial] line" "a section that isn't a serial" "$C" -- "$tmp/key1.bin"
conf "[$board]" "key = $hash1" "[$other]" "nonsense"
run 1 "line 4" "a bad line in another board's section" "$C" -- "$tmp/key1.bin"
# A board with neither keys nor open accepts nothing.
conf "[$board]" "name = blank"
run 3 "lists no key for board $board" "an empty section" "$C" -- "$tmp/key1.bin"

# A hash that differs in one digit is another key.
last=${hash1: -1}; digit=0; [[ $last == 0 ]] && digit=1
conf "[$board]" "key = ${hash1%?}$digit"
run 3 "REFUSED" "one digit off" "$C" -- "$tmp/key1.bin"

# The way around the key check is explicit.
conf "[$board]" "key = $hash1"
run 0 "skipped" "SOS_FLASH_UNGUARDED" "$C" SOS_FLASH_UNGUARDED=1 -- "$tmp/unsigned.bin"

# With a file the board must be named or found attached, whatever the image.
conf "[$board]" "key = $hash1"
run 3 "Name the board" "no serial, nothing attached" "$C" SOS_FLASH_SERIAL= -- "$tmp/key1.bin"
run 3 "not a board serial" "a serial that isn't one" "$C" SOS_FLASH_SERIAL=dev-1 -- "$tmp/key1.bin"
run 0 "($hash1)" "a lower-case serial" "$C" SOS_FLASH_SERIAL=${board,,} -- "$tmp/key1.bin"
run 3 "Name the board" "an unlisted board attached" "$C" SOS_FLASH_SERIAL= \
    SOS_USB_DEVICES="$tmp/usb-other" -- "$tmp/key1.bin"

# Keys per board: a board takes its own section's keys and only those.
conf "[$other]   # one board" "key = $hash1" "[$board]   # this one" "key = $hash2"
run 0 "accepted for board $board" "the board's own key" "$C" -- "$tmp/key2.bin"
run 3 "doesn't list for board $board" "another board's key is not this board's" "$C" -- "$tmp/key1.bin"
run 0 "accepted for board $other" "the other board takes its own" "$C" SOS_FLASH_SERIAL=$other -- "$tmp/key1.bin"
run 3 "REFUSED" "and not this board's" "$C" SOS_FLASH_SERIAL=$other -- "$tmp/key2.bin"

# A board without a section is refused, whatever the image.
conf "[$other]" "key = $hash1"
run 3 "Board $board has no section" "an unlisted board" "$C" -- "$tmp/key1.bin"
run 3 "Board $board has no section" "an unlisted board, unsigned image" "$C" -- "$tmp/unsigned.bin"

# An open board takes anything; that is said, and only for that board.
conf "[$other]" "key = $hash1" "[$board]" "open = yes   # a breadboard"
run 0 "listed as open" "an open board, unsigned image" "$C" -- "$tmp/unsigned.bin"
run 0 "listed as open" "an open board, any key" "$C" -- "$tmp/key2.bin"
run 3 "is not signed" "the other board is not open" "$C" SOS_FLASH_SERIAL=$other -- "$tmp/unsigned.bin"

# An image signed with a public development key: a warning for any board that isn't a
# development board, still flashed; nothing extra for one that is. The keys here are the
# public halves of keys/dev-INSECURE-1.pem and -2.pem.
devkey1=0c66c643cee65d14a55fd8cf2142a1fab2a769d555238f551b4836af46d61d1779efb62425ec5d3586fe42a473bdc5bd24b16df92d074d127b7301651b867124
devkey2=7c8778fd06d7f8faaaf4912910b441397aba3f9af7ba6f5fd05a819b4a2d03bba5c3a916fd26ccf8d92a44d11d170f30ba142997583df93ab0223710ecf8ea5d
# devimg <key> <version or ""> <file> [legacy]: an image signed with a dev key, with that version.
devimg() {
    { bytes $start $imagedef "09210001" "$1" "$(rep ee 64)" "ff220000" "$end"
      [[ -n $2 ]] && "${4:-version}" "$2"; } > "$3"
}
devimg "$devkey1" "${new_c:0:12}" "$tmp/dev1.bin"
devimg "$devkey2" "${new_c:0:12}" "$tmp/dev2.bin"
devhash1=e2f7cff033600f5ab00e33b6f891a0ff6e635ad0f2088613ca8b71b5f56d0d51
devhash2=b97c0fd7efb68937e733c4916b44ce4f940141c4e6ecc90994c941f396d7c910
# The shared development board, as this machine's boards.conf would have it.
benchconf=("[$bench]" "name = bench" "shared = yes" "development = yes"
    "min-image = ${floor_c:0:7}" "key = $devhash1" "key = $devhash2")
conf "[$board]" "key = $devhash1" "key = $devhash2" "key = $hash1" "${benchconf[@]}"
run 0 "WARNING. $tmp/dev1.bin is signed with a PUBLIC" "dev key, another board" "$C" -- "$tmp/dev1.bin"
run 0 "and board $board is not a development board" "second dev key, another board" "$C" -- "$tmp/dev2.bin"
run 0 "would flash" "dev key, another board: still flashed" "$C" -- "$tmp/dev1.bin"
run 0 "($devhash1)" "dev key on the development board" "$C" SOS_FLASH_SERIAL=$bench -- "$tmp/dev1.bin"
run 0 "($devhash2)" "second dev key, lower-case serial" "$C" SOS_FLASH_SERIAL=${bench,,} -- "$tmp/dev2.bin"
# no_warning <description> [VAR=value...] -- <image> : accepted, and no warning in the output.
no_warning() {
    local what=$1 out
    shift
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    out=$(env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$board \
          SOS_FLASH_PICOTOOL="$fakepico" "${env[@]}" "$flash" -n -w "$tmp/work" "$1" 2>&1 \
          < /dev/null)
    if [[ $? -ne 0 || $out == *WARNING* ]]; then
        echo "FAIL: $what: warned or refused:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}
no_warning "no warning on a development board" "$C" SOS_FLASH_SERIAL=$bench -- "$tmp/dev1.bin"
no_warning "no warning for another key" "$C" -- "$tmp/key1.bin"

# min-image: the image must contain the board's floor commit.
conf "${benchconf[@]}" "[$board]" "key = $devhash1"
b1=("$C" "SOS_FLASH_SERIAL=$bench")
devimg "$devkey1" "${old_c:0:12}" "$tmp/old.bin"
devimg "$devkey1" "${side_c:0:12}" "$tmp/side.bin"
devimg "$devkey1" "${floor_c:0:12}" "$tmp/floor.bin"
devimg "$devkey1" "${new_c:0:12}-dirty" "$tmp/dirty.bin"
devimg "$devkey1" "" "$tmp/noversion.bin"
devimg "$devkey1" "0123456789ab" "$tmp/notcommit.bin"
{ cat "$tmp/dev1.bin"; version "${floor_c:0:12}"; } > "$tmp/twoversions.bin"
run 0 "image built from ${new_c:0:12}, which contains ${floor_c:0:12}" "a new image" \
    "${b1[@]}" -- "$tmp/dev1.bin"
run 0 "contains" "the floor itself" "${b1[@]}" -- "$tmp/floor.bin"
run 0 "image built from ${new_c:0:12}" "a -dirty build of a new commit" "${b1[@]}" \
    -- "$tmp/dirty.bin"
run 3 "which doesn't contain" "an older image" "${b1[@]}" -- "$tmp/old.bin"
run 3 "min-image in" "... says where the floor comes from" "${b1[@]}" -- "$tmp/old.bin"
run 3 "which doesn't contain" "a branch without the floor" "${b1[@]}" -- "$tmp/side.bin"
run 3 "has no version" "no version in the image" "${b1[@]}" -- "$tmp/noversion.bin"
# Images built before the marker: a bare hash, found whatever byte comes before it.
devimg "$devkey1" "${new_c:0:12}" "$tmp/legacy.bin" legacy
devimg "$devkey1" "0123456789ab" "$tmp/legacy-notcommit.bin" legacy
run 0 "image built from ${new_c:0:12}" "an older image, its hash after a non-NUL byte" \
    "${b1[@]}" -- "$tmp/legacy.bin"
run 3 "has no version" "an older image whose hex isn't a commit here" "${b1[@]}" \
    -- "$tmp/legacy-notcommit.bin"
run 3 "commit 0123456789ab, not found in this" "a commit not fetched here" "${b1[@]}" \
    -- "$tmp/notcommit.bin"
run 3 "git fetch?" "... with the hint" "${b1[@]}" -- "$tmp/notcommit.bin"
run 3 "names 2 commits" "two commits named" "${b1[@]}" -- "$tmp/twoversions.bin"
# The same commit more than once (the man install URL holds it too, -dirty or not): one commit.
{ cat "$tmp/dev1.bin"; version "${new_c:0:12}-dirty"; printf '/%s/man/pages.tar.gz\0' "${new_c:0:12}"; } \
    > "$tmp/samecommit.bin"
run 0 "image built from ${new_c:0:12}" "one commit named three times" "${b1[@]}" \
    -- "$tmp/samecommit.bin"
legacy "${new_c:0:12}" >> "$tmp/legacy.bin"
run 0 "image built from ${new_c:0:12}" "an older image naming its commit twice" "${b1[@]}" \
    -- "$tmp/legacy.bin"
run 0 "would flash" "a board without min-image: no floor" "$C" -- "$tmp/old.bin"
# The settings' new format: a board whose floor is from before it takes no image with it, until the
# floor is raised to one that has it. And then none from before.
conf "[$bench]" "name = bench" "min-image = ${floor_c:0:7}" "key = $devhash1"
devimg "$devkey1" "${records_c:0:12}" "$tmp/records.bin"
run 3 "can't read the settings bench has" "new settings on a board with the old" "${b1[@]}" \
    SOS_BOARD_WHO= -- "$tmp/records.bin"
conf "[$bench]" "name = bench" "min-image = ${records_c:0:7}" "key = $devhash1"
run 0 "would flash" "new settings, the floor raised" "${b1[@]}" SOS_BOARD_WHO= -- "$tmp/records.bin"
run 3 "which doesn't contain" "old settings on a board changed over" "${b1[@]}" -- "$tmp/dev1.bin"
# The floor may be a tag; one this checkout doesn't have can't be checked.
conf "[$bench]" "name = bench" "min-image = floor-tag" "key = $devhash1"
run 0 "contains ${floor_c:0:12}" "min-image as a tag" "${b1[@]}" SOS_BOARD_WHO= -- "$tmp/dev1.bin"
run 3 "which doesn't contain" "min-image as a tag: an older image" "${b1[@]}" -- "$tmp/old.bin"
conf "[$bench]" "name = bench" "min-image = no-such-tag" "key = $devhash1"
run 1 "min-image no-such-tag" "a floor that isn't here" "${b1[@]}" -- "$tmp/dev1.bin"

# Release images (issue #658), on a board with min-image: SOS-VERSION is a release tag exactly. The tag must be here, name
# the image's commit and be on origin/main (a patch release: or on origin/release/vX.Y). Off the
# main line: off, from new, which contains the floor. Tags are unsigned here (tag.gpgsign=false).
conf "${benchconf[@]}" "[$board]" "key = $devhash1"
git -C "$repo" checkout -q -b off "$new_c"
off_c=$(commit off)
tag() {         # tag <name> <commit>
    git -C "$repo" -c user.name=t -c user.email=t@t -c tag.gpgsign=false \
        tag -a -m "SOS $1" "$1" "$2" || { echo "FAIL: can't make test tag $1" >&2; exit 1; }
}
git -C "$repo" update-ref refs/remotes/origin/main "$new_c"
tag v0.1.0 "$new_c"
tag v0.3.0 "$off_c"
tag v0.3.1 "$off_c"
# described <text>: the SOS-VERSION record as the build puts it in an image.
described() { printf 'SOS-VERSION=%s\0' "$1"; }
relimg() {      # relimg <commit> <describe> <file>
    devimg "$devkey1" "${1:0:12}" "$3"
    described "$2" >> "$3"
}
relimg "$new_c" v0.1.0 "$tmp/rel.bin"
relimg "$new_c" v0.9.0 "$tmp/rel-notag.bin"
relimg "$floor_c" v0.1.0 "$tmp/rel-mislabeled.bin"
relimg "$off_c" v0.3.0 "$tmp/rel-offmain.bin"
relimg "$off_c" v0.3.1 "$tmp/rel-patch.bin"
relimg "$new_c" "v0.1.0-1-g${new_c:0:12}" "$tmp/rel-between.bin"
relimg "$new_c" "v0.1.0-dirty" "$tmp/rel-dirty.bin"
{ cat "$tmp/rel.bin"; described v0.1.1; } > "$tmp/rel-two.bin"
run 0 "image: $tmp/rel.bin, release v0.1.0 (sha256" "a release image: its tag on the image line" \
    "${b1[@]}" -- "$tmp/rel.bin"
run 0 "would flash $tmp/rel.bin, release v0.1.0" "a release image: its tag on the last line" \
    "${b1[@]}" -- "$tmp/rel.bin"
run 0 "is release v0.1.0, on main" "a release image" "${b1[@]}" -- "$tmp/rel.bin"
run 3 "git fetch --tags" "a release tag not here" "${b1[@]}" -- "$tmp/rel-notag.bin"
run 3 "isn't what it says it is" "a tag that names another commit" "${b1[@]}" \
    -- "$tmp/rel-mislabeled.bin"
run 3 "is not on main" "a release tag off main" "${b1[@]}" -- "$tmp/rel-offmain.bin"
run 3 "is not on main" "a patch tag with no release branch" "${b1[@]}" \
    -- "$tmp/rel-patch.bin"
git -C "$repo" update-ref refs/remotes/origin/release/v0.3 "$off_c"
run 0 "is release v0.3.1, on release/v0.3" "a patch release on its branch" "${b1[@]}" \
    -- "$tmp/rel-patch.bin"
run 3 "is not on main" "a .0 release on a release branch" "${b1[@]}" \
    -- "$tmp/rel-offmain.bin"
run 0 "image built from ${new_c:0:12}" "between tags, checked by commit" "${b1[@]}" \
    -- "$tmp/rel-between.bin"
run 0 "image: $tmp/rel-dirty.bin (sha256" "a -dirty build of a tag isn't a release" "${b1[@]}" \
    -- "$tmp/rel-dirty.bin"
run 3 "names 2 versions" "two versions named" "${b1[@]}" -- "$tmp/rel-two.bin"
run 0 "would flash $tmp/rel-notag.bin, release v0.9.0" "a board without min-image: no tag check" \
    "$C" SOS_FLASH_SERIAL=$board -- "$tmp/rel-notag.bin"
# min-image may name a release tag.
conf "[$bench]" "name = bench" "shared = yes" "min-image = v0.1.0" "key = $devhash1"
run 0 "contains ${new_c:0:12}" "a tag as the floor" "${b1[@]}" -- "$tmp/rel.bin"
run 3 "which doesn't contain" "older than a tag floor" "${b1[@]}" -- "$tmp/floor.bin"
conf "[$bench]" "name = bench" "shared = yes" "min-image = v9.9.9" "key = $devhash1"
run 1 "min-image v9.9.9" "a floor tag not here" "${b1[@]}" -- "$tmp/dev1.bin"

# A shared board: the caller without a terminal must hold its slot (tools/board/lock.sh),
# unless SOS_FLASH_NO_LOCK. A board not shared needs no slot.
conf "${benchconf[@]}" "[$board]" "key = $devhash1"
run 0 "bench: slot held by tester" "the slot is the caller's" "${b1[@]}" -- "$tmp/dev1.bin"
run 3 "held by \"tester\"" "someone else's slot" "${b1[@]}" SOS_BOARD_WHO=other -- "$tmp/dev1.bin"
run 3 "held by \"tester\"" "no SOS_BOARD_WHO, no terminal" "${b1[@]}" SOS_BOARD_WHO= -- "$tmp/dev1.bin"
run 0 "SLOT NOT CHECKED" "the override" "${b1[@]}" SOS_BOARD_WHO=other SOS_FLASH_NO_LOCK=1 \
    -- "$tmp/dev1.bin"
"$lock" release --board bench --who tester >/dev/null
run 3 "Nobody holds bench's slot" "a free slot" "${b1[@]}" -- "$tmp/dev1.bin"
run 3 "Nobody holds bench's slot" "a free slot, no terminal, no SOS_BOARD_WHO: no take" \
    "${b1[@]}" SOS_BOARD_WHO= -- "$tmp/dev1.bin"
run 0 "would flash" "a board not shared: no slot needed" "$C" -- "$tmp/old.bin"
"$lock" take --board bench --who tester --expect 5 --note t >/dev/null

# No board named: the one listed board attached is the one, with its checks; two attached
# are refused; an unlisted one attached isn't picked.
att=("$C" SOS_FLASH_SERIAL= SOS_USB_DEVICES="$tmp/usb-bench")
run 0 "no board named, and bench ($bench) is attached: it is the one" "attached: noticed" \
    "${att[@]}" -- "$tmp/dev1.bin"
run 0 "slot held by tester" "attached: the slot is checked" "${att[@]}" -- "$tmp/dev1.bin"
run 3 "which doesn't contain" "attached: an older image" "${att[@]}" -- "$tmp/old.bin"
run 3 "held by \"tester\"" "attached: someone else's slot" "${att[@]}" SOS_BOARD_WHO=other \
    -- "$tmp/dev1.bin"
run 3 "which doesn't contain" "attached, guard skipped: the floor still checked" "${att[@]}" \
    SOS_FLASH_UNGUARDED=1 -- "$tmp/old.bin"
run 3 "Attached and listed" "two listed boards attached" "$C" SOS_FLASH_SERIAL= \
    SOS_USB_DEVICES="$tmp/usb-two" -- "$tmp/dev1.bin"
run 0 "would flash" "a listed board attached, another named: the named one's checks" \
    "$C" SOS_FLASH_SERIAL=$board SOS_USB_DEVICES="$tmp/usb-bench" -- "$tmp/old.bin"
run 0 "would flash" "no file: an attached board is not looked at" "$N" SOS_FLASH_SERIAL= \
    SOS_USB_DEVICES="$tmp/usb-bench" -- "$tmp/old.bin"

# A shared board: no burn image and no console-only-forced one (#478), unless
# SOS_FLASH_SPECIAL_IMAGE. A board that isn't shared takes them.
{ cat "$tmp/dev1.bin"; printf 'THIS IS THE BURN IMAGE: it can write OTP\0'; } > "$tmp/burn.bin"
{ cat "$tmp/dev1.bin"; printf 'build: console-only forced\n\0'; } > "$tmp/co.bin"
{ cat "$tmp/dev1.bin"; printf 'build: test commands, console-only forced\n\0'; } > "$tmp/tco.bin"
run 3 "is the burn image" "a burn image" "${b1[@]}" -- "$tmp/burn.bin"
{ cat "$tmp/dev1.bin"; printf 'THIS IMAGE HAS THE PERMANENT COMMANDS (secure)\0'; } > "$tmp/perm.bin"
run 3 "with the permanent commands" "an image that can end a board" "${b1[@]}" -- "$tmp/perm.bin"
run 3 "console-only-forced" "a console-only-forced image" "${b1[@]}" -- "$tmp/co.bin"
run 3 "console-only-forced" "test commands, console-only forced" "${b1[@]}" -- "$tmp/tco.bin"
run 3 "is the burn image" "attached: a burn image" "${att[@]}" -- "$tmp/burn.bin"
run 0 "allowed (SOS_FLASH_SPECIAL_IMAGE is set)" "a burn image, allowed" "${b1[@]}" \
    SOS_FLASH_SPECIAL_IMAGE=1 -- "$tmp/burn.bin"
run 0 "would flash" "a board not shared: a burn image" "$C" -- "$tmp/burn.bin"
run 0 "would flash" "no file: a burn image" "$N" -- "$tmp/burn.bin"

# A person at a terminal (script(1) gives one) with SOS_BOARD_WHO unset: a shared board's slot
# is taken for the flash under their login name and given back, whatever the outcome; held by
# someone else, it says who and for how long and stops. An agent's rules are unchanged above.
# tty <expected status> <text> <description> [VAR=value...] -- <flash.sh args...>
tty() {
    local want=$1 text=$2 what=$3 out status=0 cmd
    shift 3
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    cmd=$(printf '%q ' "$flash" "$@")
    out=$(env -u SOS_FLASH_UNGUARDED -u SOS_BOARD_WHO XDG_CONFIG_HOME="$tmp/noconfig" \
          SOS_FLASH_PICOTOOL="$fakepico" PATH="$tmp/bin:$PATH" USER=pat "${env[@]}" \
          script -qefc "$cmd" /dev/null 2>&1 < /dev/null | tr -d '\r') || status=$?
    check "$want" "$text" "$what" "$out" "$status"
}
held_by() {     # the holder of bench's slot now, or "free"
    "$lock" holder --board bench 2>/dev/null || echo free
}
conf "${benchconf[@]}"
tty 3 "bench is held by tester (0 of 5 min): try later, or SOS_BOARD_WHO=<that name>" \
    "a person, the slot held by someone else" "${b1[@]}" -- -n -w "$tmp/work" "$tmp/dev1.bin"
tty 3 "bench is held by tester" "... and for real: nothing loaded" "${b1[@]}" \
    -- -w "$tmp/work" "$tmp/dev1.bin"
[[ ! -e $tmp/load-args ]] || { echo "FAIL: a refused person's flash loaded"; failed=$((failed + 1)); }
tty 0 "slot held by tester" "a person who names the slot: as before" "${b1[@]}" \
    SOS_BOARD_WHO=tester -- -n -w "$tmp/work" "$tmp/dev1.bin"
"$lock" release --board bench --who tester >/dev/null
tty 0 "the slot is free: this takes it under pat" "a person, a free slot, -n" "${b1[@]}" \
    -- -n -w "$tmp/work" "$tmp/dev1.bin"
[[ $(held_by) == free ]] || { echo "FAIL: -n took the slot"; failed=$((failed + 1)); }
tty 0 "slot taken under pat for this run" "a person, a free slot: taken" "${b1[@]}" \
    -- -w "$tmp/work" "$tmp/dev1.bin"
[[ $(cat "$tmp/load-holder" 2>/dev/null) == pat ]] ||
    { echo "FAIL: the slot wasn't pat's during the load: $(cat "$tmp/load-holder" 2>/dev/null)"
      failed=$((failed + 1)); }
[[ $(cat "$tmp/load-args" 2>/dev/null) == *"--ser $bench"* ]] ||
    { echo "FAIL: the load didn't name the board: $(cat "$tmp/load-args" 2>/dev/null)"
      failed=$((failed + 1)); }
[[ $(held_by) == free ]] || { echo "FAIL: the slot wasn't given back: $(held_by)"; failed=$((failed + 1)); }
rm -f "$tmp/load-args" "$tmp/load-holder"
tty 1 "fake load failure" "a person, a failed load" "${b1[@]}" FAKE_LOAD_FAIL=1 \
    -- -w "$tmp/work" "$tmp/dev1.bin"
[[ $(cat "$tmp/load-holder" 2>/dev/null) == pat ]] ||
    { echo "FAIL: a failed load: the slot wasn't pat's during it"; failed=$((failed + 1)); }
[[ $(held_by) == free ]] ||
    { echo "FAIL: a failed load: the slot wasn't given back: $(held_by)"; failed=$((failed + 1)); }
tty 3 "which doesn't contain" "a person, a refused image: nothing taken" "${b1[@]}" \
    -- -w "$tmp/work" "$tmp/old.bin"
[[ $(held_by) == free ]] || { echo "FAIL: a refused image took the slot"; failed=$((failed + 1)); }
# The board found attached rather than named: the same, and the load names it.
rm -f "$tmp/load-args"
tty 0 "slot taken under pat" "a person, the board attached" "${att[@]}" \
    -- -w "$tmp/work" "$tmp/dev1.bin"
[[ $(cat "$tmp/load-args" 2>/dev/null) == *"--ser $bench"* ]] ||
    { echo "FAIL: attached: the load didn't name the board"; failed=$((failed + 1)); }
[[ $(held_by) == free ]] || { echo "FAIL: attached: the slot wasn't given back"; failed=$((failed + 1)); }
# An image for an update slot: the board's slot is given back too, after a failure as well.
{ cat "$tmp/dev1.bin"; printf 'SOS-UPDATE=pico2_w/adalogger/0\0'; } > "$tmp/dev1-slot.bin"
tty 0 "slot taken under pat" "a person, an image for an update slot" "${b1[@]}" \
    -- -w "$tmp/work" "$tmp/dev1-slot.bin"
[[ $(held_by) == free ]] || { echo "FAIL: update slot: the board wasn't given back"; failed=$((failed + 1)); }
tty 1 "fake erase failure" "the same, and a step fails" "${b1[@]}" FAKE_STEP_FAIL=erase \
    -- -w "$tmp/work" "$tmp/dev1-slot.bin"
[[ $(held_by) == free ]] || { echo "FAIL: a failed step kept the board"; failed=$((failed + 1)); }
# The slot already the person's (taken by hand): used, and not given back.
"$lock" take --board bench --who pat --expect 30 --note t >/dev/null
tty 0 "slot held by pat" "a person who holds it already" "${b1[@]}" -- -w "$tmp/work" "$tmp/dev1.bin"
[[ $(held_by) == pat ]] || { echo "FAIL: a slot taken by hand was given back"; failed=$((failed + 1)); }
"$lock" release --board bench --who pat >/dev/null
# Others waiting for a free slot: a person doesn't jump the queue.
sleep 300 &
waiter=$!
printf '%s\x1f%s\x1f5\x1fqueued\x1f\x1f\n' "$waiter" "$(date +%s)" > "$tmp/slots/bench.queue"
tty 3 "others are waiting for it" "a person, others queued" "${b1[@]}" -- -w "$tmp/work" "$tmp/dev1.bin"
kill "$waiter" 2>/dev/null
: > "$tmp/slots/bench.queue"
# A board that isn't shared: no slot, terminal or not.
conf "[$board]" "key = $devhash1"
tty 0 "would flash" "a person, a board not shared" "$C" SOS_FLASH_SERIAL=$board \
    -- -n -w "$tmp/work" "$tmp/dev1.bin"
"$lock" take --board bench --who tester --expect 5 --note t >/dev/null

# With -n nothing is flashed, and it says what it would do.
conf "[$board]" "key = $hash1"
run 0 "would flash" "dry run" "$C" -- "$tmp/key1.bin"

# The signature must verify, not only be made with an accepted key (#325).
conf "[$board]" "key = $hash1"
run 0 "signature verified" "a verified signature is said" "$C" -- "$tmp/key1.bin"
run 3 "signature doesn't verify" "a bad signature" "$C" FAKE_SIG=incorrect -- "$tmp/key1.bin"
run 3 "picotool: signature incorrect" "the reason is shown" "$C" FAKE_SIG=incorrect -- "$tmp/key1.bin"
run 3 "hash incorrect" "a bad hash" "$C" FAKE_HASH=incorrect -- "$tmp/key1.bin"
run 0 "signature verified" "no hash line: the signature alone" "$C" FAKE_HASH=none -- "$tmp/key1.bin"
run 3 "signature not shown" "picotool fails" "$C" FAKE_FAIL=1 -- "$tmp/key1.bin"
run 3 "isn't installed" "no picotool" "$C" SOS_FLASH_PICOTOOL="$tmp/absent-picotool" -- "$tmp/key1.bin"
run 0 "flash guard: off" "no file: no check, no picotool needed" "$N" SOS_FLASH_PICOTOOL="$tmp/absent-picotool" -- "$tmp/key1.bin"
conf "[$board]" "open = yes"
run 0 "listed as open" "an open board: not checked" "$C" FAKE_SIG=incorrect -- "$tmp/key1.bin"

# With the real picotool: a small image sealed (signed and hashed, as the build does) with the
# public development key keys/dev-INSECURE-1.pem, then the same with one signature byte changed.
if command -v picotool >/dev/null; then
    bytes $start $imagedef "ff010000" "$end" > "$tmp/plain.bin"
    head -c 256 /dev/zero >> "$tmp/plain.bin"
    # The version, for the floor check.
    version "${new_c:0:12}" >> "$tmp/plain.bin"       # 24 bytes: the image stays aligned
    # picotool 2.3.1's seal writes a bad signature now and then (1 in 50 to 300; #325): seal
    # again until `picotool info -b` verifies it, up to 3 times, as tools/seal-check.sh does.
    sealed=false
    for _ in 1 2 3; do
        if picotool seal --quiet "$tmp/plain.bin" "$tmp/sealed.bin" \
                "$root/keys/dev-INSECURE-1.pem" --sign --hash >/dev/null 2>&1 &&
                grep -Eq '^ *signature: *verified' < <(picotool info -b "$tmp/sealed.bin" 2>&1); then
            sealed=true
            break
        fi
    done
    if $sealed; then
        # The SIGNATURE item: its header (type 0x09, 0x21 words), 64 key bytes, then 64 bytes of
        # signature; flip one of those.
        at=$(od -An -v -tx1 -w4 "$tmp/sealed.bin" | grep -n '^ 09 21' | head -1 | cut -d: -f1)
        if [[ -n $at ]]; then
            sig_byte=$(( (at - 1) * 4 + 4 + 64 + 10 ))
            cp "$tmp/sealed.bin" "$tmp/badsig.bin"
            old=$(od -An -tu1 -j "$sig_byte" -N1 "$tmp/badsig.bin" | tr -d ' ')
            printf '%b' "\\$(printf '%03o' $((old ^ 1)))" |
                dd of="$tmp/badsig.bin" bs=1 seek="$sig_byte" conv=notrunc status=none
            conf "${benchconf[@]}"
            # It has no binary info, so the board check that follows refuses it: the real
            # picotool's answer for an image whose board can't be read (fails closed).
            run 3 "signature verified" "real picotool: a sealed image" "${b1[@]}" \
                SOS_FLASH_PICOTOOL=picotool -- "$tmp/sealed.bin"
            run 3 "no pico_board line" "real picotool: no binary info, board refused" \
                "${b1[@]}" SOS_FLASH_PICOTOOL=picotool -- "$tmp/sealed.bin"
            run 3 "signature doesn't verify" "real picotool: one signature byte changed" \
                "${b1[@]}" SOS_FLASH_PICOTOOL=picotool -- "$tmp/badsig.bin"
        else
            echo "FAIL: real picotool: no SIGNATURE item found in the sealed image"
            failed=$((failed + 1))
        fi
    else
        echo "FAIL: real picotool: sealing a small image failed 3 times"
        failed=$((failed + 1))
    fi
else
    echo "flash guard: picotool not installed: the real-signature checks are skipped"
fi

# The board's type (board =, docs/design/board-plus2w.md §6.2): the image must be built for it,
# read from its binary info, and an image whose board can't be read is refused (fails closed).
plus=EEEEEEEEEEEEEEEE
conf "[$board]" "key = $hash1" "[$plus]" "name = plus" "board = pimoroni_pico_plus2_w_rp2350" \
    "key = $hash1" "[$other]" "open = yes"
run 0 "image built for pico2_w, this board's type" "no board =: pico2_w" "$C" -- "$tmp/key1.bin"
run 3 "is built for pimoroni_pico_plus2_w_rp2350, and this board is pico2_w" \
    "a Plus 2 W image on a Pico 2 W" "$C" FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 -- "$tmp/key1.bin"
run 0 "image built for pimoroni_pico_plus2_w_rp2350" "a Plus 2 W image on the Plus 2 W" "$C" \
    SOS_FLASH_SERIAL=$plus FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 -- "$tmp/key1.bin"
run 3 "is built for pico2_w, and this board is pimoroni_pico_plus2_w_rp2350" \
    "a Pico 2 W image on the Plus 2 W" "$C" SOS_FLASH_SERIAL=$plus -- "$tmp/key1.bin"
run 3 "is built for pico2, and this board is pico2_w" "a plain Pico 2 image on a Pico 2 W" "$C" \
    FAKE_BOARD=pico2 -- "$tmp/key1.bin"
run 3 "no pico_board line" "no binary info: refused" "$C" FAKE_BOARD=none -- "$tmp/key1.bin"
run 3 "picotool failed: ERROR: fake board failure" "picotool fails on the board: refused" "$C" \
    FAKE_BOARD_FAIL=1 -- "$tmp/key1.bin"
run 3 "is built for pico2_w, and this board is" "-n says it too, and nothing is loaded" "$C" \
    SOS_FLASH_SERIAL=$plus -- "$tmp/key1.bin"
run 3 "is built for pimoroni_pico_plus2_w_rp2350" "an open board checks the type too" "$C" \
    SOS_FLASH_SERIAL=$other FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 -- "$tmp/unsigned.bin"
run 3 "is built for pico2_w, and this board is" "SOS_FLASH_UNGUARDED: the type still checked" \
    "$C" SOS_FLASH_SERIAL=$plus SOS_FLASH_UNGUARDED=1 -- "$tmp/unsigned.bin"
run 3 "isn't installed, so the board" "no picotool on an open board: refused" "$C" \
    SOS_FLASH_SERIAL=$other SOS_FLASH_PICOTOOL="$tmp/absent-picotool" -- "$tmp/unsigned.bin"
run 0 "flash guard: off" "no file: the type isn't checked" "$N" \
    FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 -- "$tmp/key1.bin"
conf "[$board]" "board = pico_w"
run 1 "board: pico2_w or pimoroni_pico_plus2_w_rp2350" "a board type SOS doesn't build" \
    "$C" -- "$tmp/key1.bin"
# For real (no -n): a type refusal loads nothing.
rm -f "$tmp/load-args"
conf "[$plus]" "name = plus" "board = pimoroni_pico_plus2_w_rp2350" "key = $hash1"
out=$(env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$plus \
      SOS_FLASH_PICOTOOL="$fakepico" PATH="$tmp/bin:$PATH" "$C" \
      "$flash" -w "$tmp/work" "$tmp/key1.bin" 2>&1 < /dev/null)
check 3 "is built for pico2_w, and this board is" "for real: a type refusal" "$out" "$?"
[[ ! -e $tmp/load-args ]] || { echo "FAIL: a type refusal loaded: $(cat "$tmp/load-args")"
                               failed=$((failed + 1)); }
out=$(env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$plus \
      SOS_FLASH_PICOTOOL="$fakepico" PATH="$tmp/bin:$PATH" "$C" FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 \
      "$flash" -w "$tmp/work" "$tmp/key1.bin" 2>&1 < /dev/null)
check 0 "image built for pimoroni_pico_plus2_w_rp2350" "for real: the right type loads" "$out" "$?"
[[ $(cat "$tmp/load-args" 2>/dev/null) == *"--ser $plus"* ]] ||
    { echo "FAIL: the right type didn't load: $(cat "$tmp/load-args" 2>/dev/null)"; failed=$((failed + 1)); }
rm -f "$tmp/load-args"

# An image that can run from an update slot (it has a SOS-UPDATE record) goes in slot A, after the
# partition table, and then slot B and what `update back` needs are blanked; one without goes at the
# start of flash.
{ cat "$tmp/key1.bin"; printf 'SOS-UPDATE=pimoroni_pico_plus2_w_rp2350/adalogger/0\0'; } > "$tmp/slot.bin"
{ cat "$tmp/key1.bin"; printf 'SOS-UPDATE=\0'; } > "$tmp/mark.bin"      # the mark alone, as in code
slotrun() {     # slotrun <image> [VAR=...]: for real, on the Plus
    local image=$1; shift
    rm -f "$tmp/slot-calls" "$tmp/loaded.bin"
    env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$plus \
        SOS_FLASH_PICOTOOL="$fakepico" PATH="$tmp/bin:$PATH" "$C" \
        FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 "$@" "$flash" -w "$tmp/work" "$image" 2>&1 < /dev/null
}
out=$(slotrun "$tmp/slot.bin"); check 0 "flash guard: signature verified" "a slot image loads" "$out" "$?"
mapfile -t calls < <(cat "$tmp/slot-calls" 2>/dev/null)
[[ ${#calls[@]} -eq 4 && ${calls[0]} == "load -v --ignore-partitions "*" -t bin -o 0x10000000 -F --ser $plus" &&
   ${calls[1]} == "erase -r 0x10410000 0x10411000 -F --ser $plus" &&
   ${calls[2]} == "erase -r 0x10810000 0x10811000 -F --ser $plus" &&
   ${calls[3]} == "reboot --ser $plus" ]] ||
    { echo "FAIL: a slot image's steps:"; printf '  %s\n' "${calls[@]}"; failed=$((failed + 1)); }
{ printf TABLE; head -c 65531 /dev/zero | tr '\0' '\377'; cat "$tmp/slot.bin"; } > "$tmp/want.bin"
cmp "$tmp/want.bin" "$tmp/loaded.bin" ||
    { echo "FAIL: the table, the blank and the image aren't where they belong"; failed=$((failed + 1)); }
# A Pico 2 W's slots are in other places (its flash has 4 MB), with a partition table of its own.
{ cat "$tmp/key1.bin"; printf 'SOS-UPDATE=pico2_w/adalogger/1\0'; } > "$tmp/slot4.bin"
conf "[$plus]" "name = plus" "board = pico2_w" "key = $hash1"
out=$(slotrun "$tmp/slot4.bin" FAKE_BOARD=pico2_w)
check 0 "flash guard: signature verified" "a Pico 2 W's slot image loads" "$out" "$?"
mapfile -t calls < <(cat "$tmp/slot-calls" 2>/dev/null)
[[ ${#calls[@]} -eq 4 && ${calls[1]} == "erase -r 0x101fa000 0x101fb000 -F --ser $plus" &&
   ${calls[2]} == "erase -r 0x103f2000 0x103f3000 -F --ser $plus" ]] ||
    { echo "FAIL: a Pico 2 W slot image's steps:"; printf '  %s\n' "${calls[@]}"; failed=$((failed + 1)); }
{ printf TABLE; head -c 8187 /dev/zero | tr '\0' '\377'; cat "$tmp/slot4.bin"; } > "$tmp/want.bin"
cmp "$tmp/want.bin" "$tmp/loaded.bin" ||
    { echo "FAIL: a Pico 2 W's table, blank and image aren't where they belong"; failed=$((failed + 1)); }
conf "[$plus]" "name = plus" "board = pimoroni_pico_plus2_w_rp2350" "key = $hash1"
out=$(slotrun "$tmp/slot.bin" FAKE_TABLE_FAIL=1)
check 1 "fake table failure" "no partition table" "$out" "$?"
[[ ! -e $tmp/slot-calls ]] || { echo "FAIL: without a table the board was touched"; failed=$((failed + 1)); }
# A step that fails ends the run, with the steps after it not done.
n=1
for step in load erase reboot; do
    fail=("FAKE_STEP_FAIL=$step")
    [[ $step == load ]] && fail=(FAKE_LOAD_FAIL=1)
    out=$(slotrun "$tmp/slot.bin" "${fail[@]}"); check 1 "fake $step failure" "a failed $step" "$out" "$?"
    [[ $(wc -l < "$tmp/slot-calls") -eq $n ]] ||
        { echo "FAIL: after a failed $step: $(cat "$tmp/slot-calls")"; failed=$((failed + 1)); }
    n=$((n * 2))        # the load, then the first erase, then both and the reboot
done
for image in key1 mark; do
    out=$(slotrun "$tmp/$image.bin"); check 0 "flash guard" "no slot record ($image)" "$out" "$?"
    if [[ $(cat "$tmp/slot-calls") != "load -v -x "*" -o 0x10000000 -f --ser $plus" ]] ||
            ! cmp "$tmp/$image.bin" "$tmp/loaded.bin"; then
        echo "FAIL: $image wasn't loaded as before: $(cat "$tmp/slot-calls")"
        failed=$((failed + 1))
    fi
done
# A board that shows up in BOOTSEL after picotool stopped looking: waited for, by its serial, and
# loaded once more, for both kinds of image; a slot image's other steps follow once.
mkdir -p "$tmp/usb-late/1-4"
late() {        # late <image> [VAR=...]: the board still runs its firmware when picotool gives up
    echo 2e8a > "$tmp/usb-late/1-4/idVendor"
    echo 0009 > "$tmp/usb-late/1-4/idProduct"
    echo "$plus" > "$tmp/usb-late/1-4/serial"
    slotrun "$1" SOS_USB_DEVICES="$tmp/usb-late" SOS_FLASH_BOOTSEL_WAIT=3 \
        SOS_FLASH_BOOTSEL_SETTLE=0 FAKE_LATE=1 "${@:2}"
}
never=SOS_FLASH_BOOTSEL_WAIT=1          # a wait that runs out: as short as it can be set
# The pauses load.sh makes, one a line in $tmp/sleeps: a stand-in sleep ahead of the real one.
mkdir "$tmp/sleep"
printf '#!/usr/bin/env bash\necho "$*" >> "%s"\nexec "%s" "$@"\n' "$tmp/sleeps" "$(type -P sleep)" \
    > "$tmp/sleep/sleep"
chmod +x "$tmp/sleep/sleep"
steps() {       # steps <description> <picotool's commands, in order>
    local got
    got=$(cut -d' ' -f1 "$tmp/slot-calls" | xargs)
    [[ $got == "$2" ]] || { echo "FAIL: $1: picotool was run as: $got (wanted $2)"; failed=$((failed + 1)); }
}
# The first with the pause before the second load as load.sh has it for a real board: 1 s.
out=$(late "$tmp/key1.bin" FAKE_SHOWS=$plus SOS_FLASH_BOOTSEL_SETTLE= PATH="$tmp/sleep:$tmp/bin:$PATH")
check 0 "it is there now; loading once more" "a late board" "$out" "$?"
steps "a late board" "load load"
grep -qx 1 "$tmp/sleeps" ||
    { echo "FAIL: no pause of 1 s before the second load: $(xargs < "$tmp/sleeps")"; failed=$((failed + 1)); }
[[ $(sort -u "$tmp/slot-calls" | wc -l) -eq 1 ]] ||
    { echo "FAIL: the second load differs: $(cat "$tmp/slot-calls")"; failed=$((failed + 1)); }
out=$(late "$tmp/slot.bin" FAKE_SHOWS=$plus)
check 0 "it is there now; loading once more" "a late board, a slot image" "$out" "$?"
steps "a late board, a slot image" "load load erase erase reboot"
out=$(late "$tmp/slot.bin" FAKE_SHOWS=$plus FAKE_LATE=2)
check 1 "didn't find it again" "late twice: no third load" "$out" "$?"
steps "late twice" "load load"
out=$(late "$tmp/key1.bin" "$never")
check 1 "Nothing was written" "a board that never shows up" "$out" "$?"
steps "a board that never shows up" "load"
out=$(late "$tmp/key1.bin" FAKE_SHOWS=$other "$never")
check 1 "Nothing was written" "another board shows up" "$out" "$?"
steps "another board shows up" "load"
# picotool says it succeeded, but never loaded: the same, and slot B isn't touched without a load.
out=$(late "$tmp/slot.bin" FAKE_QUIET=1 FAKE_SHOWS=$plus)
check 0 "it is there now; loading once more" "status 0 without a load" "$out" "$?"
steps "status 0 without a load" "load load erase erase reboot"
out=$(late "$tmp/slot.bin" FAKE_QUIET=1 "$never")
check 1 "Nothing was written" "status 0 without a load, and never there" "$out" "$?"
steps "status 0 without a load, and never there" "load"
# No serial to wait for (no boards.conf, none named): said, and no second load.
out=$(late "$tmp/key1.bin" FAKE_QUIET=1 SOS_FLASH_SERIAL= "$N")
check 1 "picotool ended without loading" "no serial" "$out" "$?"
steps "no serial" "load"
# The log of picotool's output can't be written: not known, so no second load and no claim.
rm -f "$tmp/work/load.log"
mkdir -p "$tmp/work/load.log/x"
out=$(late "$tmp/slot.bin" FAKE_LATE=0)
check 1 "isn't known" "no log" "$out" "$?"
[[ $out != *"Nothing was written"* ]] || { echo "FAIL: no log: said nothing was written"; failed=$((failed + 1)); }
steps "no log" "load"
rm -rf "$tmp/work/load.log"
# A load that began and failed may have written something.
out=$(late "$tmp/slot.bin" FAKE_LATE=0 FAKE_BEGAN_FAIL=1 FAKE_SHOWS=$plus)
check 7 "Loading into" "a load that failed half way" "$out" "$?"
steps "a load that failed half way" "load"
out=$(late "$tmp/key1.bin" FAKE_LOAD_FAIL=1 FAKE_SHOWS=$plus)
check 1 "fake load failure" "any other failure" "$out" "$?"
steps "any other failure" "load"

run 0 "it goes in update slot A" "-n says where it goes" "$C" SOS_FLASH_SERIAL=$plus \
    FAKE_BOARD=pimoroni_pico_plus2_w_rp2350 -- "$tmp/slot.bin"

# An ELF or a UF2 file is not a .bin: refused before anything is checked or loaded.
conf "[$board]" "key = $hash1"
{ printf '\177ELF'; cat "$tmp/key1.bin"; } > "$tmp/image.elf"
{ printf 'UF2\n'; cat "$tmp/key1.bin"; } > "$tmp/image.uf2"
run 3 "is an ELF file; this loads a .bin" "an ELF file" "$C" -- "$tmp/image.elf"
run 3 "is a UF2 file" "a UF2 file" "$C" -- "$tmp/image.uf2"
run 3 "is an ELF file" "an ELF file, no boards.conf" "$N" -- "$tmp/image.elf"

# cc-once.sh at work: the runs above asked for one tool, with one command.
if [[ $(wc -l < "$tmp/cc/built") -ne 1 ]]; then
    echo "FAIL: the tool was compiled $(wc -l < "$tmp/cc/built") times, not once"
    failed=$((failed + 1))
fi

if [[ $failed -eq 0 ]]; then
    echo "flash guard: all checks passed"
fi
exit "$failed"
