#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Flash a firmware image over USB with picotool, after checking which key it is signed with.
# `ninja flash` runs this.
#
#   tools/flash.sh [-n] [-w workdir] <sos.bin>
#
# The guard: a board with secure boot runs only firmware signed with a key whose hash is in its
# OTP memory. Flash anything else and it doesn't start; it sits in the USB bootloader until a
# good image is loaded. That is easy to do by accident, from a checkout whose build isn't set
# up to sign. So when this machine's boards.conf lists the keys a board accepts, an image that
# isn't signed with one of them is refused before anything is sent to the board.
#
# boards.conf (tools/board/boards.sh has the format; docs/development.md, "Boards and board
# slots") belongs to the machine, not to a checkout: $SOS_BOARDS_CONF, else
# ${XDG_CONFIG_HOME:-~/.config}/sos/boards.conf. A section per board, by serial, with its
# accepted key hashes (the hash `bootkey` prints and a board's OTP holds; no private key), or
# `open = yes` for a board that takes anything.
#
# No file: no key check, no slot, no floor, and the image is flashed as before (this says so); a
# fresh clone needs nothing. With a file, the board is the one named (SOS_FLASH_SERIAL=<serial>)
# or, with none named, the one listed board attached; a board without a section is refused.
# SOS_FLASH_UNGUARDED=1 flashes without the key check.
#
# An image signed with one of the public development keys (keys/dev-INSECURE-*.pem) and going
# to a board not marked `development = yes` gets a warning: anyone can sign with those keys.
#
# The signature must also verify (picotool info -b; #325): a seal that wrote a bad signature
# gives an image signed "with" an accepted key that no board will start.
#
# It guards this script only. `picotool load` typed by hand goes around it.
#
# Per board, from its section:
#   - board = <PICO_BOARD> (default pico2_w): the image must be built for it. Its pico_board
#     (the SDK's binary info, `picotool info -l`) is compared with the board's type, and an image
#     whose board can't be read is refused (docs/design/board-plus2w.md §6.2).
#   - min-image = <commit or tag>: the image must be built from a commit that contains it
#     (older images can't read the board's saved configuration). On such a board a release
#     image (its SOS-VERSION a release tag exactly, issue #658) must also be what it says: the
#     tag here (git fetch --tags), naming the image's commit, on origin/main (or, for a patch
#     release vX.Y.Z with Z > 0, on origin/release/vX.Y). The commit follows
#     "SOS-COMMIT=" in the image (cmake/version.cmake; in an older image, a bare 12-digit hash
#     that is a commit here); an image whose commit can't be found here is refused.
#   - shared = yes: the slot (tools/board/lock.sh). A caller without a terminal (an agent, a
#     script) must hold it and say so: SOS_BOARD_WHO=<the name it is held under>. A person at a
#     terminal with SOS_BOARD_WHO unset gets it for the flash, under their login name, and it is
#     given back afterwards whatever happens; if someone else holds it, this says who and for
#     how long, and stops (3). SOS_FLASH_NO_LOCK=1 flashes without it, for emergencies. A shared
#     board also refuses a burn image (SOS_BURN_IMAGE) or a console-only-forced one
#     (SOS_FORCE_CONSOLE_ONLY), which a reused build directory keeps in its cache;
#     SOS_FLASH_SPECIAL_IMAGE=1 allows them.
# The checks are in tools/board/boards.sh, which tools/provision.sh uses too.
#
# Where it goes: an image that can run from an update slot (docs/design/ota.md §3) says so with a
# record, SOS-UPDATE=. It is loaded with the partition table (tools/slots.json) into slot A, and
# slot B is blanked, so that the image flashed is the one that starts. Any other image goes at the
# start of flash, over a partition table if there was one. The stores at the end of flash stay as
# they are either way.
#
# A board can take longer to show up in BOOTSEL than picotool waits (about 6 s). picotool then
# stops before it writes anything; this waits for the board, by its serial, and loads once more.
#
#   -n  check only: say what would happen, send nothing to the board
#   -w  where to build the helper (default: a temporary directory)
#
# Exit status: 0 flashed (or, with -n, would be), 3 refused by the guard, 1 anything else.

# boards_conf, board_serial and board_*[]: set by tools/board/boards.sh, sourced below.
# shellcheck disable=SC2154
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
dry='' work=''
while getopts "nw:" opt; do
    case $opt in
    n) dry=1 ;;
    w) work=$OPTARG ;;
    *) sed -n '8p' "$0" >&2; exit 1 ;;
    esac
done
shift $((OPTIND - 1))
image=${1:-}
[[ -n $image && -r $image ]] || { echo "usage: $0 [-n] [-w workdir] <sos.bin>" >&2; exit 1; }

# One copy of the image, made now: every check below and the load read it, so a rebuild into
# the same directory during the run can't swap the file between them (#565). Its hash is said.
made_work=''
if [[ -z $work ]]; then
    work=$(mktemp -d)
    made_work=1
    trap 'rm -rf "$work"' EXIT
fi
mkdir -p "$work"
src=$image
image=$work/image.bin
cp -- "$src" "$image"
img_hash=$(sha256sum < "$image")
# A .bin is loaded as it is, at the start of flash: an ELF or a UF2 file would be written as raw
# bytes and never start. The build's sos.bin sits next to its sos.elf and sos.uf2.
case $(head -c 4 "$image" | od -An -tx1 | tr -d ' \n') in
7f454c46) kind='an ELF' ;;
5546320a) kind='a UF2' ;;
*) kind='' ;;
esac
if [[ -n $kind ]]; then
    echo "flash guard: REFUSED. $src is $kind file; this loads a .bin (the build's sos.bin," >&2
    echo "  next to its sos.elf and sos.uf2)." >&2
    exit 3
fi
# A release image says so: its SOS-VERSION record (cmake/version.cmake) is the tag exactly.
# (Between tags, "v0.1.0-3-g<commit>", or -dirty, it isn't one.)
release=$(grep -aoE 'SOS-VERSION=[[:alnum:].+-]+' "$image" | head -1 || true)
release=${release#SOS-VERSION=}
[[ $release =~ ^v[0-9]+\.[0-9]+\.[0-9]+(-rc\.[0-9]+)?$ ]] || release=''
echo "image: $src${release:+, release $release} (sha256 ${img_hash%% *})"

# shellcheck source=/dev/null
. "$root/tools/board/boards.sh"
boards_load
own_open='' serial=''
if [[ -n ${SOS_FLASH_KEYS:-} || -e ${XDG_CONFIG_HOME:-$HOME/.config}/sos/flash-keys ]] &&
        ! boards_present; then
    echo "flash guard: NOTE. The key list flash-keys (or \$SOS_FLASH_KEYS) is not read any more:" >&2
    echo "  the keys go in $boards_conf now (docs/development.md, \"Boards and board" >&2
    echo "  slots\"). Until it exists, nothing below is checked for any board." >&2
fi
if ! boards_present; then
    echo "flash guard: off (no $boards_conf); the image's signature is not checked"
else
    boards_target "${SOS_FLASH_SERIAL:-}"
    serial=$board_serial
    if [[ -z $serial ]]; then
        echo "flash guard: REFUSED. Name the board: SOS_FLASH_SERIAL=<its 16-digit serial>." >&2
        echo "  This machine lists its boards in $boards_conf, and none of them is" >&2
        echo "  attached. \`version\` on the board's console and \`picotool info\` show the serial." >&2
        exit 3
    fi
    if [[ ! $serial =~ ^[0-9A-F]{16}$ ]]; then
        echo "flash guard: REFUSED. $serial is not a board serial (16 hex digits)." >&2
        exit 3
    fi
    if [[ -z ${board_name[$serial]+x} ]]; then
        echo "flash guard: REFUSED. Board $serial has no section in $boards_conf." >&2
        echo "  Add [$serial] with the key hashes it accepts, or 'open = yes' if it takes" >&2
        echo "  anything. Check the serial first: is this the board you meant?" >&2
        exit 3
    fi
    [[ ${board_open[$serial]} == yes ]] && own_open=1
    read -ra accepted <<< "${board_keys[$serial]}"
    whose="board $serial (${board_name[$serial]})"
fi

if [[ -n ${SOS_FLASH_UNGUARDED:-} ]]; then
    echo "flash guard: skipped (SOS_FLASH_UNGUARDED is set)"
elif ! boards_present; then
    :
elif [[ -n $own_open ]]; then
    echo "flash guard: board $serial is listed as open; the image's signature is not checked"
else
    if [[ ${#accepted[@]} -eq 0 ]]; then
        echo "flash guard: REFUSED. $boards_conf lists no key for $whose," >&2
        echo "  so no image can be accepted for it. Add its keys (key = <hash>) under" >&2
        echo "  [$serial], or 'open = yes' there if it takes anything." >&2
        exit 3
    fi

    ${HOSTCC:-cc} -std=c11 -O1 -Wall -Wextra -I"$root/src" \
        -o "$work/sos-imgkey" "$root/tools/host/imgkey.c" "$root/src/core/bootkey.c"
    status=0
    "$work/sos-imgkey" "$image" > "$work/pubkey" || status=$?
    case $status in
    0) ;;
    3)
        echo "flash guard: REFUSED. $src is not signed." >&2
        echo "  $boards_conf says $whose takes signed firmware only." >&2
        echo "  Set SOS_SIGN_KEY for this checkout (docs/development.md, \"Signed builds\")," >&2
        echo "  configure again and rebuild." >&2
        exit 3 ;;
    4)
        echo "flash guard: REFUSED. $src doesn't look like a firmware image" >&2
        echo "  (no image description found), so its signature can't be checked." >&2
        exit 3 ;;
    *)
        echo "flash guard: checking $src failed" >&2
        exit 1 ;;
    esac
    [[ $(stat -c %s "$work/pubkey") -eq 64 ]] || { echo "flash guard: bad key length" >&2; exit 1; }
    hash=$(sha256sum < "$work/pubkey")
    hash=${hash%% *}
    found=
    for h in "${accepted[@]}"; do
        [[ $h == "$hash" ]] && found=1
    done
    if [[ -z $found ]]; then
        echo "flash guard: REFUSED. $src is signed with a key that $boards_conf" >&2
        echo "  doesn't list for $whose:" >&2
        echo "  $hash" >&2
        echo "  A board with secure boot would not start it." >&2
        exit 3
    fi
    echo "flash guard: signed with a key accepted for $whose ($hash)"

    # The signature itself (#325): an accepted key isn't enough. picotool's seal sometimes
    # writes a signature that doesn't verify, and a board with secure boot refuses such an
    # image and stays in the USB bootloader. picotool checks it (with the key in the image,
    # which is the one accepted above); "hash", when the image has one, must verify too.
    # SOS_FLASH_PICOTOOL: another picotool (the test's stand-in).
    pt=${SOS_FLASH_PICOTOOL:-picotool}
    if ! command -v "$pt" >/dev/null; then
        echo "flash guard: REFUSED. picotool ($pt) isn't installed, so the signature of" >&2
        echo "  $src can't be checked." >&2
        exit 3
    fi
    status=0
    info=$("$pt" info "$image" -b 2>&1) || status=$?
    sig=$(sed -n 's/^ *signature: *//p' <<<"$info" | head -1)
    ihash=$(sed -n 's/^ *hash: *//p' <<<"$info" | head -1)
    if [[ $status -ne 0 || $sig != verified || ( -n $ihash && $ihash != verified ) ]]; then
        echo "flash guard: REFUSED. $src's signature doesn't verify" >&2
        echo "  (picotool: signature ${sig:-not shown}${ihash:+, hash $ihash})." >&2
        echo "  A board with secure boot would not start it. picotool's seal sometimes writes a" >&2
        echo "  bad signature (#325): build again, and check with: picotool info $src -b" >&2
        exit 3
    fi
    echo "flash guard: signature verified"

    # The public development keys (keys/dev-INSECURE-*.pem): anyone can sign with them, so a
    # board whose OTP holds one of these hashes runs anyone's firmware. Fine on a development
    # board; on any other it is a mistake, most likely in boards.conf, and worth saying loudly
    # before it is copied into a board's OTP.
    public_dev_keys=(
        e2f7cff033600f5ab00e33b6f891a0ff6e635ad0f2088613ca8b71b5f56d0d51   # dev-INSECURE-1
        b97c0fd7efb68937e733c4916b44ce4f940141c4e6ecc90994c941f396d7c910   # dev-INSECURE-2
    )
    if [[ " ${public_dev_keys[*]} " == *" $hash "* && ${board_dev[$serial]} != yes ]]; then
        echo "flash guard: WARNING. $src is signed with a PUBLIC development key," >&2
        echo "  and board $serial is not a development board. Anyone can sign with that key:" >&2
        echo "  a board whose OTP holds its hash runs anyone's firmware. Take the key out of" >&2
        echo "  [$serial] in $boards_conf unless the board is meant to be open;" >&2
        echo "  a development board says 'development = yes' there." >&2
    fi
fi

# The board's own checks: a recent enough image, no burn image on a shared board, and a shared
# board's slot (see the top of this file; tools/board/boards.sh, shared with tools/provision.sh).
# A slot taken here for a person is given back on the way out, whatever happens.
if boards_present && [[ -n $serial ]]; then
    board_image_name=$src board_check_image "$image"
    if [[ -n $dry ]]; then
        board_check_slot take dry
    else
        trap 'board_release; [[ -n $made_work ]] && rm -rf "$work"' EXIT
        trap 'exit 130' HUP INT TERM
        board_check_slot take
    fi
fi

slots=''
grep -aqE 'SOS-UPDATE=[[:alnum:]_]+/[[:alnum:]_-]+/[0-9]' "$image" && slots=1

if [[ -n $dry ]]; then
    [[ -n $slots ]] && echo "it goes in update slot A, with the partition table; slot B is blanked"
    echo "would flash $src${release:+, release $release} (sha256 ${img_hash%% *})"
    exit 0
fi
command -v picotool >/dev/null || { echo "picotool not found" >&2; exit 1; }
# -f: reboot a running board into BOOTSEL for the load. -v: verify. -x: run it afterwards.
# The copy is what was checked above, so it is what is loaded; flash is mapped at 0x10000000.
# Upper case, as the board reports it.
# The board found in boards.conf (named or attached), else the one named, if any.
ser=()
serial=${serial:-${SOS_FLASH_SERIAL:-}}
[[ -n $serial ]] && ser=(--ser "${serial^^}")

# in_bootsel: whether the board is on USB in its bootloader, read from sysfs as boards.sh does.
in_bootsel() {
    local d
    for d in "${SOS_USB_DEVICES:-/sys/bus/usb/devices}"/*/; do
        [[ $(cat "$d/idVendor" "$d/idProduct" "$d/serial" 2>/dev/null | tr -s '[:space:]' ' ') == \
            "2e8a 000f ${serial^^} " ]] && return 0
    done
    return 1
}

# load_once <options...>: `picotool load` for this board. 0: loaded. 1: the load never began, so
# nothing was written: the board was too late for picotool, which then either fails ("Despite the
# reboot attempt, no accessible ... devices") or, with the board's firmware still on USB, ends with
# status 0 all the same. A load that began says "Loading into". Any other failure may have written
# something, and ends the run.
load_once() {
    local status said st
    rm -f "$work/load.log"
    picotool load "$@" "${ser[@]}" | tee "$work/load.log"
    st=("${PIPESTATUS[@]}")
    status=${st[0]}
    said=$(tr -s '[:space:]' ' ' < "$work/load.log")        # picotool wraps its lines
    if [[ $said == *"Loading into "* ]]; then
        [[ $status -eq 0 ]] || exit "$status"
        return 0
    fi
    if [[ ${st[1]} -ne 0 ]]; then
        echo "flash: picotool's output couldn't be kept in $work/load.log, so whether it loaded" \
            "isn't known (picotool's status: $status). Look at the board, then flash again." >&2
        exit 1
    fi
    [[ $status -eq 0 || $said == *"Despite the reboot attempt, no accessible"* ]] || exit "$status"
    return 1
}

# load <options...>: load_once, and once more if the board came up too late.
# SOS_FLASH_BOOTSEL_WAIT: how long to wait for it, in seconds (the tests').
load() {
    local end
    load_once "$@" && return
    if [[ -z $serial ]]; then
        echo "flash: picotool ended without loading: the board wasn't in BOOTSEL in time." \
            "Nothing was written." >&2
        exit 1
    fi
    echo "flash: picotool stopped looking for the board before it wrote anything; waiting for" \
        "${serial^^} in BOOTSEL"
    end=$((SECONDS + ${SOS_FLASH_BOOTSEL_WAIT:-20}))
    until in_bootsel; do
        if ((SECONDS >= end)); then
            echo "flash: ${serial^^} didn't show up in BOOTSEL. Nothing was written." >&2
            exit 1
        fi
        sleep 0.5
    done
    sleep 1                             # udev: until this user may open it
    echo "flash: it is there now; loading once more"
    load_once "$@" && return
    echo "flash: picotool didn't find it again. Nothing was written." >&2
    exit 1
}

if [[ -n $slots ]]; then
    # One file from the start of flash: the table, blank up to slot A, the image. Then slot B's
    # first sector is blanked. In that order, so that a load cut short leaves what is in B to
    # start. -F: the board stays in BOOTSEL in between. (tests/slots_test.cmake holds the
    # offsets here to src/core/slot.h and tools/slots.json.)
    picotool partition create --quiet "$root/tools/slots.json" "$work/table.bin" -t bin
    table=$(stat -c %s "$work/table.bin")
    ((table > 0 && table <= 4096)) || { echo "the partition table is $table bytes" >&2; exit 1; }
    head -c $((0x10000 - table)) /dev/zero | tr '\0' '\377' | cat "$work/table.bin" - "$image" \
        > "$work/flash.bin"
    load -v --ignore-partitions "$work/flash.bin" -t bin -o 0x10000000 -F
    picotool erase -r 0x10410000 0x10411000 -F "${ser[@]}"
    picotool reboot "${ser[@]}"
    exit 0
fi
# picotool wants the file first, then its type and offset, then the options that pick and
# reboot the device, together at the end.
load -v -x "$image" -t bin -o 0x10000000 -f
