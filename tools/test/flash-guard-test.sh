#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the guard in tools/flash.sh: which images it accepts for which key lists. It runs
# flash.sh with -n (check only), so no board is needed. The images are a few bytes built here
# from the block format (RP2350 datasheet section 5.9): one unsigned, two signed with made-up
# keys. Their signatures are made up too, so the signature check (#325) goes to a stand-in
# picotool that says what FAKE_SIG and FAKE_HASH tell it. When the real picotool is installed,
# it also seals a small image with a public development key and checks that the guard takes it,
# and refuses it with one byte of the signature changed. Exits with the number of failed checks.
#
# Usage: tools/test/flash-guard-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
flash=$root/tools/flash.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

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

# The stand-in picotool: `info <image> -b` prints the two lines the guard reads.
cat > "$tmp/fakepicotool" <<'FAKE'
#!/usr/bin/env bash
[[ ${FAKE_FAIL:-} ]] && { echo "ERROR: fake failure" >&2; exit 1; }
echo "Program Information"
[[ ${FAKE_HASH:-verified} == none ]] || echo " hash:          ${FAKE_HASH:-verified}"
echo " signature:     ${FAKE_SIG:-verified}"
FAKE
chmod +x "$tmp/fakepicotool"

# dev-1's own checks (a recent enough image, the board's slot) run against a repository and a
# slot directory of the test's own: commits old -> floor -> new, and side, from old, which
# doesn't contain floor. The floor is floor; "tester" holds dev-1's slot.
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
printf '# the floor\n%s\n' "${floor_c:0:7}" > "$tmp/min-image"
export SOS_FLASH_GIT=$repo SOS_FLASH_MIN_IMAGE=$tmp/min-image SOS_BOARD_SLOTS=$tmp/slots
export SOS_BOARD_WHO=tester
unset SOS_FLASH_NO_LOCK SOS_FLASH_SPECIAL_IMAGE
# The USB devices attached, as /sys/bus/usb/devices shows them: none, unless a run says so
# (this machine may have dev-1 attached, and an unnamed board would then be dev-1).
mkdir -p "$tmp/usb-none" "$tmp/usb-dev1/1-4" "$tmp/usb-dev1/usb1" "$tmp/usb-other/1-4"
echo F94525FD61D9A1CC > "$tmp/usb-dev1/1-4/serial"
echo 0000:02:00.0 > "$tmp/usb-dev1/usb1/serial"
echo AAAAAAAAAAAAAAAA > "$tmp/usb-other/1-4/serial"
export SOS_USB_DEVICES=$tmp/usb-none
"$root/tools/board/lock.sh" take --who tester --expect 5 >/dev/null
# version <text> : a version string as the build puts it in an image, between NULs.
version() { printf 'SOS-COMMIT=%s\0' "$1"; }
# legacy <text>: as an image built before the marker had it, right after a byte that isn't NUL
# (the linker put it after a pointer table in #419's image).
# shellcheck disable=SC2329  # called through devimg's "${4:-version}"
legacy() { printf '\020%s\0' "$1"; }

# run <expected status> <text expected in the output> <description> [VAR=value...] -- <image>
run() {
    local want=$1 text=$2 what=$3 out status=0
    shift 3
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    out=$(env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$board \
          SOS_FLASH_PICOTOOL="$tmp/fakepicotool" "${env[@]}" \
          "$flash" -n -w "$tmp/work" "$1" 2>&1) || status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        echo "FAIL: $what: status $status (wanted $want), output:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}

list() { printf '%s\n' "$@" > "$tmp/keys"; }
board=AAAAAAAAAAAAAAAA          # the board named in every run unless a run says otherwise
other=BBBBBBBBBBBBBBBB

# No list: nothing is checked, anything goes, and it says so.
run 0 "flash guard: off" "no list, unsigned image" SOS_FLASH_KEYS="$tmp/absent" -- "$tmp/unsigned.bin"
run 0 "flash guard: off" "no list in the default place" -- "$tmp/key1.bin"

# The default place is ${XDG_CONFIG_HOME}/sos/flash-keys.
mkdir -p "$tmp/config/sos"
printf '%s\n' "$hash1" > "$tmp/config/sos/flash-keys"
run 0 "accepted for every board ($hash1)" "list in the default place" XDG_CONFIG_HOME="$tmp/config" -- "$tmp/key1.bin"
run 3 "REFUSED" "list in the default place refuses" XDG_CONFIG_HOME="$tmp/config" -- "$tmp/key2.bin"

# One key listed.
list "$hash1"
run 0 "($hash1)" "listed key" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
run 3 "is not signed" "unsigned image with a list" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/unsigned.bin"
run 3 "$hash2" "another key: refused, its hash shown" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key2.bin"
run 3 "doesn't look like a firmware image" "not an image" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/zeros.bin"

# Two keys, with comments, blank lines, upper case and a comment after a hash.
list "# the boards on this machine" "" "${hash1^^}   # in use" "  $hash2" "#$hash2"
run 0 "accepted for" "first of two" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
run 0 "accepted for" "second of two" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key2.bin"
run 3 "is not signed" "unsigned with two keys listed" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/unsigned.bin"

# A list that can't be trusted stops everything, signed or not.
list "$hash1" "not a hash"
run 1 "line 2 is not a key hash" "a bad line" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
list "${hash1:0:63}"
run 1 "is not a key hash" "a short hash" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
list "${hash1}0"
run 1 "is not a key hash" "a long hash" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
list "# nothing yet"
run 3 "lists no key" "an empty list accepts nothing" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"

# A hash that differs in one digit is another key.
last=${hash1: -1}; digit=0; [[ $last == 0 ]] && digit=1
list "${hash1%?}$digit"
run 3 "REFUSED" "one digit off" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"

# The way around it is explicit.
list "$hash1"
run 0 "skipped" "SOS_FLASH_UNGUARDED" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_UNGUARDED=1 -- "$tmp/unsigned.bin"

# With a list the board must be named, whatever the image; without a list it need not be.
list "$hash1"
run 3 "Name the board" "no serial with a list" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL= -- "$tmp/key1.bin"
run 3 "Name the board" "a serial that isn't one" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=dev-1 -- "$tmp/key1.bin"
run 0 "flash guard: off" "no serial and no list" SOS_FLASH_KEYS="$tmp/absent" SOS_FLASH_SERIAL= -- "$tmp/key1.bin"
run 0 "($hash1)" "a lower-case serial" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=aaaaaaaaaaaaaaaa -- "$tmp/key1.bin"

# Keys per board: a board takes its own section's keys and only those.
list "[$other]   # one board" "$hash1" "[$board]   # this one" "$hash2"
run 0 "accepted for board $board ($hash2)" "the board's own key" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key2.bin"
run 3 "doesn't list for board $board" "another board's key is not this board's" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
run 0 "accepted for board $other ($hash1)" "the other board takes its own" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$other -- "$tmp/key1.bin"
run 3 "REFUSED" "and not this board's" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$other -- "$tmp/key2.bin"
run 3 "is not signed" "unsigned for a board with a section" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/unsigned.bin"
run 0 "accepted for board" "the section is found whatever the case" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=${board,,} -- "$tmp/key2.bin"

# Once there are sections, a board without one is refused, whatever the image: the list is
# then a list of the boards this machine flashes, and this isn't one of them.
list "[$other]" "$hash1"
run 3 "Board $board has no section" "an unlisted board" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
run 3 "Board $board has no section" "an unlisted board, unsigned image" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/unsigned.bin"
# A hash before the first section would belong to no board.
list "$hash1" "[$board]" "$hash2"
run 1 "before its first [serial] line" "a hash outside the sections" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key2.bin"
# A section with nothing in it accepts nothing.
list "[$board]"
run 3 "lists no key for board $board" "an empty section" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"

# An open board takes anything; that is said, and only for that board.
list "[$other]" "$hash1" "[$board]" "open   # the second development board"
run 0 "listed as open" "an open board, unsigned image" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/unsigned.bin"
run 0 "listed as open" "an open board, any key" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key2.bin"
run 3 "is not signed" "the other board is not open" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$other -- "$tmp/unsigned.bin"

# Mistakes in the sections stop everything.
list "open"
run 1 "is not a key hash" "'open' outside a section" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
list "[$board]" "open" "$hash1"
run 1 "can't be both" "open and keys" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
list "[$board]" "[dev-1]"
run 1 "line 2 is not a key hash" "a section that isn't a serial" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
list "[$board]" "$hash1" "[$other]" "nonsense"
run 1 "line 4 is not a key hash" "a bad line in another board's section" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"

# An image signed with a public development key: a warning for any board that isn't a
# development board, still flashed; nothing extra for dev-1. The keys here are the public
# halves of keys/dev-INSECURE-1.pem and -2.pem.
dev1=F94525FD61D9A1CC
devkey1=0c66c643cee65d14a55fd8cf2142a1fab2a769d555238f551b4836af46d61d1779efb62425ec5d3586fe42a473bdc5bd24b16df92d074d127b7301651b867124
devkey2=7c8778fd06d7f8faaaf4912910b441397aba3f9af7ba6f5fd05a819b4a2d03bba5c3a916fd26ccf8d92a44d11d170f30ba142997583df93ab0223710ecf8ea5d
# devimg <key> <version or ""> <file>: an image signed with a dev key, with that version string.
devimg() {      # devimg <key> <version or ""> <file> [legacy]
    { bytes $start $imagedef "09210001" "$1" "$(rep ee 64)" "ff220000" "$end"
      [[ -n $2 ]] && "${4:-version}" "$2"; } > "$3"
}
devimg "$devkey1" "${new_c:0:12}" "$tmp/dev1.bin"
devimg "$devkey2" "${new_c:0:12}" "$tmp/dev2.bin"
devhash1=e2f7cff033600f5ab00e33b6f891a0ff6e635ad0f2088613ca8b71b5f56d0d51
devhash2=b97c0fd7efb68937e733c4916b44ce4f940141c4e6ecc90994c941f396d7c910
list "$devhash1" "$devhash2" "$hash1"
run 0 "WARNING. $tmp/dev1.bin is signed with a PUBLIC" "dev key, another board" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/dev1.bin"
run 0 "and board $board is not a development board" "second dev key, another board" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/dev2.bin"
run 0 "would flash" "dev key, another board: still flashed" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/dev1.bin"
run 0 "($devhash1)" "dev key on dev-1" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$dev1 -- "$tmp/dev1.bin"
run 0 "($devhash2)" "second dev key on dev-1, lower-case serial" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=${dev1,,} -- "$tmp/dev2.bin"
# no_warning <description> [VAR=value...] -- <image> : accepted, and no warning in the output.
no_warning() {
    local what=$1 out
    shift
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    out=$(env -u SOS_FLASH_UNGUARDED XDG_CONFIG_HOME="$tmp/noconfig" SOS_FLASH_SERIAL=$board \
          SOS_FLASH_PICOTOOL="$tmp/fakepicotool" "${env[@]}" "$flash" -n -w "$tmp/work" "$1" 2>&1)
    if [[ $? -ne 0 || $out == *WARNING* ]]; then
        echo "FAIL: $what: warned or refused:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}
no_warning "no warning on dev-1" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$dev1 -- "$tmp/dev1.bin"
no_warning "no warning for another key" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"

# dev-1: the image must contain the floor commit (tools/board/min-image).
list "$devhash1"
d1=(SOS_FLASH_KEYS="$tmp/keys" "SOS_FLASH_SERIAL=$dev1")
devimg "$devkey1" "${old_c:0:12}" "$tmp/old.bin"
devimg "$devkey1" "${side_c:0:12}" "$tmp/side.bin"
devimg "$devkey1" "${floor_c:0:12}" "$tmp/floor.bin"
devimg "$devkey1" "${new_c:0:12}-dirty" "$tmp/dirty.bin"
devimg "$devkey1" "" "$tmp/noversion.bin"
devimg "$devkey1" "0123456789ab" "$tmp/notcommit.bin"
{ cat "$tmp/dev1.bin"; version "${floor_c:0:12}"; } > "$tmp/twoversions.bin"
run 0 "image built from ${new_c:0:12}, which contains ${floor_c:0:12}" "dev-1: a new image" \
    "${d1[@]}" -- "$tmp/dev1.bin"
run 0 "contains" "dev-1: the floor itself" "${d1[@]}" -- "$tmp/floor.bin"
run 0 "image built from ${new_c:0:12}" "dev-1: a -dirty build of a new commit" "${d1[@]}" \
    -- "$tmp/dirty.bin"
run 3 "which doesn't contain" "dev-1: an older image" "${d1[@]}" -- "$tmp/old.bin"
run 3 "which doesn't contain" "dev-1: a branch without the floor" "${d1[@]}" -- "$tmp/side.bin"
run 3 "has no version" "dev-1: no version in the image" "${d1[@]}" -- "$tmp/noversion.bin"
# Images built before the marker: a bare hash, found whatever byte comes before it.
devimg "$devkey1" "${new_c:0:12}" "$tmp/legacy.bin" legacy
devimg "$devkey1" "0123456789ab" "$tmp/legacy-notcommit.bin" legacy
run 0 "image built from ${new_c:0:12}" "dev-1: an older image, its hash after a non-NUL byte" \
    "${d1[@]}" -- "$tmp/legacy.bin"
run 3 "has no version" "dev-1: an older image whose hex isn't a commit here" "${d1[@]}" \
    -- "$tmp/legacy-notcommit.bin"
run 3 "commit 0123456789ab, not found in this" "dev-1: a commit not fetched here" "${d1[@]}" \
    -- "$tmp/notcommit.bin"
run 3 "git fetch?" "dev-1: ... with the hint" "${d1[@]}" -- "$tmp/notcommit.bin"
run 3 "names 2 commits" "dev-1: two commits named" "${d1[@]}" -- "$tmp/twoversions.bin"
# The same commit more than once (the man install URL holds it too, -dirty or not): one commit.
{ cat "$tmp/dev1.bin"; version "${new_c:0:12}-dirty"; printf '/%s/man/pages.bundle\0' "${new_c:0:12}"; } \
    > "$tmp/samecommit.bin"
run 0 "image built from ${new_c:0:12}" "dev-1: one commit named three times" "${d1[@]}" \
    -- "$tmp/samecommit.bin"
legacy "${new_c:0:12}" >> "$tmp/legacy.bin"
run 0 "image built from ${new_c:0:12}" "dev-1: an older image naming its commit twice" "${d1[@]}" \
    -- "$tmp/legacy.bin"
run 0 "would flash" "another board: no minimum" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$board \
    -- "$tmp/old.bin"
printf '# nothing\n' > "$tmp/min-empty"
run 1 "can't read the minimum image commit" "dev-1: an empty min-image" "${d1[@]}" \
    SOS_FLASH_MIN_IMAGE="$tmp/min-empty" -- "$tmp/dev1.bin"

# Release images (issue #658): SOS-VERSION is a release tag exactly. The tag must be here, name
# the image's commit and be on origin/main (a patch release: or on origin/release/vX.Y). Off the
# main line: off, from new, which contains the floor. Tags are unsigned here (tag.gpgsign=false).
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
    "${d1[@]}" -- "$tmp/rel.bin"
run 0 "would flash $tmp/rel.bin, release v0.1.0" "a release image: its tag on the last line" \
    "${d1[@]}" -- "$tmp/rel.bin"
run 0 "is release v0.1.0, on main" "dev-1: a release image" "${d1[@]}" -- "$tmp/rel.bin"
run 3 "git fetch --tags" "dev-1: a release tag not here" "${d1[@]}" -- "$tmp/rel-notag.bin"
run 3 "isn't what it says it is" "dev-1: a tag that names another commit" "${d1[@]}" \
    -- "$tmp/rel-mislabeled.bin"
run 3 "is not on main" "dev-1: a release tag off main" "${d1[@]}" -- "$tmp/rel-offmain.bin"
run 3 "is not on main" "dev-1: a patch tag with no release branch" "${d1[@]}" \
    -- "$tmp/rel-patch.bin"
git -C "$repo" update-ref refs/remotes/origin/release/v0.3 "$off_c"
run 0 "is release v0.3.1, on release/v0.3" "dev-1: a patch release on its branch" "${d1[@]}" \
    -- "$tmp/rel-patch.bin"
run 3 "is not on main" "dev-1: a .0 release on a release branch" "${d1[@]}" \
    -- "$tmp/rel-offmain.bin"
run 0 "image built from ${new_c:0:12}" "dev-1: between tags, checked by commit" "${d1[@]}" \
    -- "$tmp/rel-between.bin"
run 0 "image: $tmp/rel-dirty.bin (sha256" "a -dirty build of a tag isn't a release" "${d1[@]}" \
    -- "$tmp/rel-dirty.bin"
run 3 "names 2 versions" "dev-1: two versions named" "${d1[@]}" -- "$tmp/rel-two.bin"
run 0 "would flash $tmp/rel-notag.bin, release v0.9.0" "another board: no tag check" \
    SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$board -- "$tmp/rel-notag.bin"
# min-image may name a tag.
printf '# a release\nv0.1.0\n' > "$tmp/min-tag"
run 0 "contains ${new_c:0:12}" "dev-1: a tag as the floor" "${d1[@]}" \
    SOS_FLASH_MIN_IMAGE="$tmp/min-tag" -- "$tmp/rel.bin"
run 3 "which doesn't contain" "dev-1: older than a tag floor" "${d1[@]}" \
    SOS_FLASH_MIN_IMAGE="$tmp/min-tag" -- "$tmp/floor.bin"
printf 'v9.9.9\n' > "$tmp/min-notag"
run 1 "can't read the minimum image commit" "dev-1: a floor tag not here" "${d1[@]}" \
    SOS_FLASH_MIN_IMAGE="$tmp/min-notag" -- "$tmp/dev1.bin"

# dev-1: the caller must hold its slot (tools/board/lock.sh), unless SOS_FLASH_NO_LOCK.
run 0 "slot held by tester" "dev-1: the slot is the caller's" "${d1[@]}" -- "$tmp/dev1.bin"
run 3 "held by \"tester\"" "dev-1: someone else's slot" "${d1[@]}" SOS_BOARD_WHO=other \
    -- "$tmp/dev1.bin"
run 3 "held by \"tester\"" "dev-1: no SOS_BOARD_WHO" "${d1[@]}" SOS_BOARD_WHO= -- "$tmp/dev1.bin"
run 0 "SLOT NOT CHECKED" "dev-1: the override" "${d1[@]}" SOS_BOARD_WHO=other SOS_FLASH_NO_LOCK=1 \
    -- "$tmp/dev1.bin"
"$root/tools/board/lock.sh" release --who tester >/dev/null
run 3 "Nobody holds dev-1's slot" "dev-1: a free slot" "${d1[@]}" -- "$tmp/dev1.bin"
run 0 "would flash" "another board: no slot needed" SOS_FLASH_KEYS="$tmp/keys" \
    SOS_FLASH_SERIAL=$board \
    -- "$tmp/old.bin"
"$root/tools/board/lock.sh" take --who tester --expect 5 >/dev/null

# dev-1 attached and no board named (#478): picotool would take whichever board is there, so
# dev-1's checks apply; with another board named, they don't.
att=(SOS_FLASH_KEYS="$tmp/absent" SOS_FLASH_SERIAL= SOS_USB_DEVICES="$tmp/usb-dev1")
run 0 "no board named, and dev-1 (F94525FD61D9A1CC) is attached" "attached dev-1: noticed" \
    "${att[@]}" -- "$tmp/dev1.bin"
run 0 "slot held by tester" "attached dev-1: the slot is checked" "${att[@]}" -- "$tmp/dev1.bin"
run 3 "which doesn't contain" "attached dev-1: an older image" "${att[@]}" -- "$tmp/old.bin"
run 3 "held by \"tester\"" "attached dev-1: someone else's slot" "${att[@]}" SOS_BOARD_WHO=other \
    -- "$tmp/dev1.bin"
run 3 "which doesn't contain" "attached dev-1, guard skipped: still checked" "${att[@]}" \
    SOS_FLASH_UNGUARDED=1 -- "$tmp/old.bin"
run 0 "would flash" "another board attached: no dev-1 checks" SOS_FLASH_KEYS="$tmp/absent" \
    SOS_FLASH_SERIAL= SOS_USB_DEVICES="$tmp/usb-other" -- "$tmp/old.bin"
run 0 "would flash" "dev-1 attached, another board named: no dev-1 checks" \
    SOS_FLASH_KEYS="$tmp/absent" SOS_FLASH_SERIAL=$board SOS_USB_DEVICES="$tmp/usb-dev1" \
    -- "$tmp/old.bin"

# dev-1: no burn image and no console-only-forced one (#478), unless SOS_FLASH_SPECIAL_IMAGE.
{ cat "$tmp/dev1.bin"; printf 'THIS IS THE BURN IMAGE: it can write OTP\0'; } > "$tmp/burn.bin"
{ cat "$tmp/dev1.bin"; printf 'build: console-only forced\n\0'; } > "$tmp/co.bin"
{ cat "$tmp/dev1.bin"; printf 'build: test commands, console-only forced\n\0'; } > "$tmp/tco.bin"
list "$devhash1"
run 3 "is the burn image" "dev-1: a burn image" "${d1[@]}" -- "$tmp/burn.bin"
run 3 "console-only-forced" "dev-1: a console-only-forced image" "${d1[@]}" -- "$tmp/co.bin"
run 3 "console-only-forced" "dev-1: test commands, console-only forced" "${d1[@]}" -- "$tmp/tco.bin"
run 3 "is the burn image" "attached dev-1: a burn image" "${att[@]}" -- "$tmp/burn.bin"
run 0 "allowed (SOS_FLASH_SPECIAL_IMAGE is set)" "dev-1: a burn image, allowed" "${d1[@]}" \
    SOS_FLASH_SPECIAL_IMAGE=1 -- "$tmp/burn.bin"
run 0 "would flash" "another board: a burn image" SOS_FLASH_KEYS="$tmp/absent" -- "$tmp/burn.bin"

# With -n nothing is flashed, and it says what it would do.
list "$hash1"
run 0 "would flash" "dry run" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"

# The signature must verify, not only be made with an accepted key (#325).
list "$hash1"
run 0 "signature verified" "a verified signature is said" SOS_FLASH_KEYS="$tmp/keys" -- "$tmp/key1.bin"
run 3 "signature doesn't verify" "a bad signature" SOS_FLASH_KEYS="$tmp/keys" FAKE_SIG=incorrect -- "$tmp/key1.bin"
run 3 "picotool: signature incorrect" "the reason is shown" SOS_FLASH_KEYS="$tmp/keys" FAKE_SIG=incorrect -- "$tmp/key1.bin"
run 3 "hash incorrect" "a bad hash" SOS_FLASH_KEYS="$tmp/keys" FAKE_HASH=incorrect -- "$tmp/key1.bin"
run 0 "signature verified" "no hash line: the signature alone" SOS_FLASH_KEYS="$tmp/keys" FAKE_HASH=none -- "$tmp/key1.bin"
run 3 "signature not shown" "picotool fails" SOS_FLASH_KEYS="$tmp/keys" FAKE_FAIL=1 -- "$tmp/key1.bin"
run 3 "isn't installed" "no picotool" SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_PICOTOOL="$tmp/absent-picotool" -- "$tmp/key1.bin"
run 0 "flash guard: off" "no list: no check, no picotool needed" SOS_FLASH_KEYS="$tmp/absent" SOS_FLASH_PICOTOOL="$tmp/absent-picotool" -- "$tmp/key1.bin"
list "[$board]" "open"
run 0 "listed as open" "an open board: not checked" SOS_FLASH_KEYS="$tmp/keys" FAKE_SIG=incorrect -- "$tmp/key1.bin"

# With the real picotool: a small image sealed (signed and hashed, as the build does) with the
# public development key keys/dev-INSECURE-1.pem, then the same with one signature byte changed.
if command -v picotool >/dev/null; then
    bytes $start $imagedef "ff010000" "$end" > "$tmp/plain.bin"
    head -c 256 /dev/zero >> "$tmp/plain.bin"
    # The version, for dev-1's minimum-image check.
    version "${new_c:0:12}" >> "$tmp/plain.bin"       # 24 bytes: the image stays aligned
    # picotool 2.3.1's seal writes a bad signature now and then (1 in 50 to 300; #325): seal
    # again until `picotool info -b` verifies it, up to 3 times, as tools/seal-check.sh does.
    sealed=false
    for _ in 1 2 3; do
        if picotool seal --quiet "$tmp/plain.bin" "$tmp/sealed.bin" \
                "$root/keys/dev-INSECURE-1.pem" --sign --hash >/dev/null 2>&1 &&
                picotool info -b "$tmp/sealed.bin" 2>&1 | grep -Eq '^ *signature: *verified'; then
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
            list "[$dev1]" "$devhash1"
            run 0 "signature verified" "real picotool: a sealed image" SOS_FLASH_KEYS="$tmp/keys" \
                SOS_FLASH_SERIAL=$dev1 SOS_FLASH_PICOTOOL=picotool -- "$tmp/sealed.bin"
            run 3 "signature doesn't verify" "real picotool: one signature byte changed" \
                SOS_FLASH_KEYS="$tmp/keys" SOS_FLASH_SERIAL=$dev1 SOS_FLASH_PICOTOOL=picotool -- "$tmp/badsig.bin"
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

if [[ $failed -eq 0 ]]; then
    echo "flash guard: all checks passed"
fi
exit "$failed"
