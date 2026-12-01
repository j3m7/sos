#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of dev-1's checks in tools/provision.sh (#478): the slot and the minimum commit, for dev-1
# named or attached with no board named. Every run is a dry run (-n), against a repository, a
# slot directory and a USB device list of the test's own, so no board is needed or touched.
# Exits with the number of failed checks.
#
# Usage: tools/test/provision-guard-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
prov=$root/tools/provision.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
dev1=F94525FD61D9A1CC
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
printf '%s\n' "${floor_c:0:7}" > "$tmp/min-image"
printf 'hostname = sos-test\n' > "$tmp/provision.conf"     # nothing secret
mkdir -p "$tmp/usb-none" "$tmp/usb-dev1/1-4"
echo "$dev1" > "$tmp/usb-dev1/1-4/serial"
export SOS_FLASH_GIT=$repo SOS_FLASH_MIN_IMAGE=$tmp/min-image SOS_BOARD_SLOTS=$tmp/slots
export SOS_BOARD_WHO=tester SOS_USB_DEVICES=$tmp/usb-none
unset SOS_FLASH_NO_LOCK SOS_FLASH_SERIAL
"$root/tools/board/lock.sh" take --who tester --expect 5 >/dev/null

# run <expected status> <text expected in the output> <description> [VAR=value...] -- [args]
run() {
    local want=$1 text=$2 what=$3 out status=0
    shift 3
    local env=()
    while [[ $1 != -- ]]; do env+=("$1"); shift; done
    shift
    out=$(env SOS_FLASH_KEYS="$tmp/absent" "${env[@]}" \
          timeout 120 "$prov" -n -w "$tmp/work" "$@" "$tmp/provision.conf" 2>&1) ||
        status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        echo "FAIL: $what: status $status (wanted $want), output:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}

# dev-1 named: the slot and the floor.
run 0 "slot held by tester" "dev-1 named, slot held" -- -s $dev1
run 0 "would load" "dev-1 named, slot held: built" -- -s ${dev1,,}
run 3 "held by \"tester\"" "dev-1 named, someone else's slot" SOS_BOARD_WHO=other -- -s $dev1
run 3 "held by \"tester\"" "dev-1 named, no SOS_BOARD_WHO" SOS_BOARD_WHO= -- -s $dev1
run 0 "SLOT NOT CHECKED" "dev-1 named, the override" SOS_BOARD_WHO=other SOS_FLASH_NO_LOCK=1 \
    -- -s $dev1
run 3 "held by \"tester\"" "dev-1 by SOS_FLASH_SERIAL" SOS_FLASH_SERIAL=$dev1 SOS_BOARD_WHO=other --
# Refused before anything is built.
rm -rf "$tmp/work"
run 3 "Nobody holds dev-1's slot" "a free slot" SOS_BOARD_SLOTS="$tmp/free" -- -s $dev1
if [[ -e $tmp/work/sos-mkconfig ]]; then
    echo "FAIL: a refused run built the tool"
    failed=$((failed + 1))
fi

# The tree must contain the floor.
git -C "$repo" checkout -q "$old_c"
run 3 "which doesn't contain" "dev-1: a tree older than the floor" -- -s $dev1
git -C "$repo" checkout -q "$new_c"
run 0 "contains ${floor_c:0:12}" "dev-1: a tree with the floor" -- -s $dev1

# No board named and dev-1 attached: the same checks.
run 3 "dev-1 ($dev1) is attached" "attached dev-1, someone else's slot" \
    SOS_USB_DEVICES="$tmp/usb-dev1" SOS_BOARD_WHO=other --
run 0 "slot held by tester" "attached dev-1, slot held" SOS_USB_DEVICES="$tmp/usb-dev1" --

# Another board: no dev-1 checks, named or attached.
"$root/tools/board/lock.sh" release --who tester >/dev/null
run 0 "would load" "another board named, free slot" -- -s $other
run 0 "would load" "dev-1 attached, another named" SOS_USB_DEVICES="$tmp/usb-dev1" -- -s $other
run 0 "would load" "nothing attached, nothing named" --
run 3 "Nobody holds dev-1's slot" "dev-1 named, free slot" -- -s $dev1

if [[ $failed -eq 0 ]]; then
    echo "provision guard: all checks passed"
fi
exit "$failed"
