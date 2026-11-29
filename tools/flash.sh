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
# up to sign. So when this machine has a list of accepted key hashes, an image that isn't
# signed with one of them is refused before anything is sent to the board.
#
# The list is a file of SHA-256 hashes of public keys, one per line (64 hex digits; the rest of
# a line and lines starting with # are comments), the hash `bootkey` prints on a board and that
# a board's OTP holds. It holds no private key. It is looked for in:
#   $SOS_FLASH_KEYS, else ${XDG_CONFIG_HOME:-~/.config}/sos/flash-keys
# It belongs to the machine, not to a checkout, so that every checkout and worktree on the
# machine is guarded, including one with no build settings of its own.
#
# A list of hashes alone means: every board this machine flashes accepts these keys. Boards
# that differ in the keys they accept get a section each instead:
#
#   [F94525FD61D9A1CC]      # a board, by the serial `version` and picotool show
#   <hash>                  #   the keys that board accepts, and only those
#   [0123456789ABCDEF]
#   open                    #   an open board: takes anything, nothing is checked
#
# With a list, the board must be named: SOS_FLASH_SERIAL=<serial>. The keys can't be chosen
# without knowing the board, and with two boards attached picotool would otherwise pick one.
# Once the list has sections, every board needs one: a board without a section is refused, and
# a hash before the first section is an error, since it would belong to no board.
#
# No list: no guard, and the image is flashed as before (this says so). SOS_FLASH_UNGUARDED=1
# flashes without the check.
#
# An image signed with one of the public development keys (keys/dev-INSECURE-*.pem) and going
# to a board that isn't listed below as a development board gets a warning: anyone can sign
# with those keys.
#
# The signature must also verify (picotool info -b; #325): a seal that wrote a bad signature
# gives an image signed "with" an accepted key that no board will start.
#
# It guards this script only. `picotool load` typed by hand goes around it.
#
# Flashing dev-1 (SOS_FLASH_SERIAL=F94525FD61D9A1CC), two more checks; other boards skip them:
#   - The image must be built from a commit at or after the one in tools/board/min-image
#     (older images can't read the board's saved configuration). The commit follows
#     "SOS-COMMIT=" in the image (cmake/version.cmake; in an older image, a bare 12-digit hash
#     that is a commit here); an image whose commit can't be found here is refused.
#   - The caller must hold dev-1's slot (tools/board/lock.sh) and say so: SOS_BOARD_WHO=<the
#     name the slot is held under>. SOS_FLASH_NO_LOCK=1 flashes without it, for emergencies.
#
#   -n  check only: say what would happen, send nothing to the board
#   -w  where to build the helper (default: a temporary directory)
#
# Exit status: 0 flashed (or, with -n, would be), 3 refused by the guard, 1 anything else.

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

keys=${SOS_FLASH_KEYS:-${XDG_CONFIG_HOME:-$HOME/.config}/sos/flash-keys}

if [[ -n ${SOS_FLASH_UNGUARDED:-} ]]; then
    echo "flash guard: skipped (SOS_FLASH_UNGUARDED is set)"
elif [[ ! -e $keys ]]; then
    echo "flash guard: off (no key list at $keys); the image's signature is not checked"
else
    [[ -r $keys ]] || { echo "flash guard: can't read the key list $keys" >&2; exit 1; }
    serial=${SOS_FLASH_SERIAL:-}
    serial=${serial^^}
    if [[ ! $serial =~ ^[0-9A-F]{16}$ ]]; then
        echo "flash guard: REFUSED. Name the board: SOS_FLASH_SERIAL=<its 16-digit serial>." >&2
        echo "  This machine has a key list ($keys)," >&2
        echo "  and which keys are accepted depends on the board. \`version\` on the board's" >&2
        echo "  console and \`picotool info\` show the serial." >&2
        exit 3
    fi
    # The accepted hashes for this board, lower case: its own section's, or, in a list with
    # no sections, all of them. A line that is none of comment, hash, [serial] or "open" is a
    # mistake in the list, and a list with a mistake is not trusted.
    default=() own=() own_open='' has_own='' section='' sections=
    lineno=0
    while IFS= read -r line || [[ -n $line ]]; do
        lineno=$((lineno + 1))
        line=${line%%#*}
        [[ $line =~ ^[[:space:]]*$ ]] && continue
        if [[ $line =~ ^[[:space:]]*\[([0-9a-fA-F]{16})\][[:space:]]*$ ]]; then
            section=${BASH_REMATCH[1]^^}
            sections=1
            [[ $section == "$serial" ]] && has_own=1
        elif [[ $line =~ ^[[:space:]]*([0-9a-fA-F]{64})([[:space:]].*)?$ ]]; then
            if [[ -z $section ]]; then
                default+=("${BASH_REMATCH[1],,}")
            elif [[ $section == "$serial" ]]; then
                own+=("${BASH_REMATCH[1],,}")
            fi
        elif [[ $line =~ ^[[:space:]]*open[[:space:]]*$ && -n $section ]]; then
            [[ $section == "$serial" ]] && own_open=1
        else
            echo "flash guard: $keys line $lineno is not a key hash (64 hex digits)," >&2
            echo "             a [serial] line (16 hex digits) or 'open' under one" >&2
            exit 1
        fi
    done < "$keys"
    if [[ -n $has_own && -n $own_open && ${#own[@]} -gt 0 ]]; then
        echo "flash guard: $keys lists board $serial as open and with keys; it can't be both" >&2
        exit 1
    fi
    if [[ -n $sections && ${#default[@]} -gt 0 ]]; then
        echo "flash guard: $keys has key hashes before its first [serial] line." >&2
        echo "             In a list with sections every hash goes under the board it is for" >&2
        exit 1
    fi
    accepted=()
    if [[ -n $sections ]]; then
        if [[ -z $has_own ]]; then
            echo "flash guard: REFUSED. Board $serial has no section in $keys." >&2
            echo "  Add [$serial] with the key hashes it accepts, or 'open' if it takes" >&2
            echo "  anything. Check the serial first: is this the board you meant?" >&2
            exit 3
        fi
        accepted=("${own[@]}")
        whose="board $serial"
    else
        accepted=("${default[@]}")
        whose="every board"
    fi
fi

if [[ -n ${SOS_FLASH_UNGUARDED:-} || ! -e $keys ]]; then
    :
elif [[ -n $own_open ]]; then
    echo "flash guard: board $serial is listed as open; the image's signature is not checked"
else
    if [[ ${#accepted[@]} -eq 0 ]]; then
        echo "flash guard: REFUSED. $keys lists no key for $whose," >&2
        echo "  so no image can be accepted for board $serial. Add its keys under [$serial]," >&2
        echo "  or 'open' there if it takes anything." >&2
        exit 3
    fi

    if [[ -z $work ]]; then
        work=$(mktemp -d)
        trap 'rm -rf "$work"' EXIT
    fi
    mkdir -p "$work"
    ${HOSTCC:-cc} -std=c11 -O1 -Wall -Wextra -I"$root/src" \
        -o "$work/sos-imgkey" "$root/tools/host/imgkey.c" "$root/src/core/bootkey.c"
    status=0
    "$work/sos-imgkey" "$image" > "$work/pubkey" || status=$?
    case $status in
    0) ;;
    3)
        echo "flash guard: REFUSED. $image is not signed." >&2
        echo "  The key list ($keys) says board $serial takes signed firmware only." >&2
        echo "  Set SOS_SIGN_KEY for this checkout (docs/development.md, \"Signed builds\")," >&2
        echo "  configure again and rebuild." >&2
        exit 3 ;;
    4)
        echo "flash guard: REFUSED. $image doesn't look like a firmware image" >&2
        echo "  (no image description found), so its signature can't be checked." >&2
        exit 3 ;;
    *)
        echo "flash guard: checking $image failed" >&2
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
        echo "flash guard: REFUSED. $image is signed with a key that $keys" >&2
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
        echo "  $image can't be checked." >&2
        exit 3
    fi
    status=0
    info=$("$pt" info "$image" -b 2>&1) || status=$?
    sig=$(sed -n 's/^ *signature: *//p' <<<"$info" | head -1)
    ihash=$(sed -n 's/^ *hash: *//p' <<<"$info" | head -1)
    if [[ $status -ne 0 || $sig != verified || ( -n $ihash && $ihash != verified ) ]]; then
        echo "flash guard: REFUSED. $image's signature doesn't verify" >&2
        echo "  (picotool: signature ${sig:-not shown}${ihash:+, hash $ihash})." >&2
        echo "  A board with secure boot would not start it. picotool's seal sometimes writes a" >&2
        echo "  bad signature (#325): build again, and check with: picotool info $image -b" >&2
        exit 3
    fi
    echo "flash guard: signature verified"

    # The public development keys (keys/dev-INSECURE-*.pem): anyone can sign with them, so a
    # board whose OTP holds one of these hashes runs anyone's firmware. Fine on a development
    # board; on any other it is a mistake, most likely in the key list, and worth saying
    # loudly before it is copied into a board's OTP. The development boards are listed here.
    public_dev_keys=(
        e2f7cff033600f5ab00e33b6f891a0ff6e635ad0f2088613ca8b71b5f56d0d51   # dev-INSECURE-1
        b97c0fd7efb68937e733c4916b44ce4f940141c4e6ecc90994c941f396d7c910   # dev-INSECURE-2
    )
    development_boards=(
        F94525FD61D9A1CC    # dev-1
    )
    if [[ " ${public_dev_keys[*]} " == *" $hash "* && " ${development_boards[*]} " != *" $serial "* ]]; then
        echo "flash guard: WARNING. $image is signed with a PUBLIC development key," >&2
        echo "  and board $serial is not a development board. Anyone can sign with that key:" >&2
        echo "  a board whose OTP holds its hash runs anyone's firmware. Take it out of" >&2
        echo "  $keys for this board unless the board is meant to be open;" >&2
        echo "  a new development board goes in development_boards in tools/flash.sh." >&2
    fi
fi

# dev-1: a recent enough image, and the board's slot (see the top of this file).
dev1_serial=F94525FD61D9A1CC
target=${SOS_FLASH_SERIAL:-}
if [[ ${target^^} == "$dev1_serial" ]]; then
    git_dir=${SOS_FLASH_GIT:-$root}               # the test's own repository
    min_file=${SOS_FLASH_MIN_IMAGE:-$root/tools/board/min-image}
    floor=$(sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$min_file" 2>/dev/null | head -1)
    if [[ -z $floor ]] || ! floor=$(git -C "$git_dir" rev-parse --verify -q "$floor^{commit}"); then
        echo "dev-1: can't read the minimum image commit from $min_file" >&2
        exit 1
    fi
    # The version: after "SOS-COMMIT=" (cmake/version.cmake), whatever bytes surround it. An
    # image built before the marker has it bare: then every 12-digit hex run in the image is a
    # candidate, and only those that are commits of this repository count.
    mapfile -t versions < <(grep -aoE 'SOS-COMMIT=[0-9a-f]{12}(-dirty)?' "$image" |
        sed 's/^SOS-COMMIT=//' | sort -u)
    marked=true
    if [[ ${#versions[@]} -eq 0 ]]; then
        marked=false
        mapfile -t versions < <(tr -c '0-9a-z-' '\n' < "$image" |
            grep -xE '[0-9a-f]{12}(-dirty)?' | sort -u)
    fi
    commits=() unknown=()
    for c in "${versions[@]}"; do
        if full=$(git -C "$git_dir" rev-parse --verify -q "${c%-dirty}^{commit}" 2>/dev/null); then
            [[ " ${commits[*]} " == *" $full "* ]] || commits+=("$full")
        else
            unknown+=("${c%-dirty}")
        fi
    done
    if [[ ${#commits[@]} -eq 0 ]] && $marked; then
        echo "dev-1: REFUSED. $image is built from commit ${unknown[*]}, not found in this" >&2
        echo "  checkout ($git_dir): git fetch? It must contain ${floor:0:12}" >&2
        echo "  (tools/board/min-image), and that can't be checked without the commit." >&2
        exit 3
    fi
    if [[ ${#commits[@]} -eq 0 ]]; then
        echo "dev-1: REFUSED. $image has no version (SOS-COMMIT=<commit>, from" >&2
        echo "  cmake/version.cmake, nor a commit of this checkout), so whether it contains" >&2
        echo "  ${floor:0:12} (tools/board/min-image) can't be checked. Is it an SOS build?" >&2
        echo "  An image built from a branch not fetched here: git fetch, then try again." >&2
        exit 3
    fi
    if [[ ${#commits[@]} -ne 1 ]]; then
        echo "dev-1: REFUSED. $image names ${#commits[@]} commits of this repository" >&2
        echo "  (${versions[*]}), so which one it's built from is unclear." >&2
        exit 3
    fi
    if ! git -C "$git_dir" merge-base --is-ancestor "$floor" "${commits[0]}"; then
        echo "dev-1: REFUSED. $image is built from ${commits[0]:0:12}, which doesn't contain" >&2
        echo "  ${floor:0:12} (tools/board/min-image): older firmware can't read dev-1's saved" >&2
        echo "  configuration. Merge current main and build again." >&2
        exit 3
    fi
    echo "dev-1: image built from ${commits[0]:0:12}, which contains ${floor:0:12}"

    if [[ -n ${SOS_FLASH_NO_LOCK:-} ]]; then
        echo "dev-1: ************************************************************" >&2
        echo "dev-1: SLOT NOT CHECKED (SOS_FLASH_NO_LOCK is set). Someone else may be" >&2
        echo "dev-1: using the board: \`tools/board/lock.sh status\` says who." >&2
        echo "dev-1: ************************************************************" >&2
    else
        holder=$("$root/tools/board/lock.sh" holder --board dev-1 2>/dev/null) || holder=
        if [[ -z $holder ]]; then
            echo "dev-1: REFUSED. Nobody holds dev-1's slot. Take it first:" >&2
            echo "  tools/board/lock.sh take --who <name> --expect <time> --pr <n>;" >&2
            echo "  then SOS_BOARD_WHO=<name>" >&2
            exit 3
        fi
        if [[ ${SOS_BOARD_WHO:-} != "$holder" ]]; then
            echo "dev-1: REFUSED. dev-1's slot is held by \"$holder\"" >&2
            echo "  (SOS_BOARD_WHO is \"${SOS_BOARD_WHO:-}\"). Wait for it, or set" >&2
            echo "  SOS_BOARD_WHO to the name you hold it under. SOS_FLASH_NO_LOCK=1 overrides," >&2
            echo "  for emergencies." >&2
            exit 3
        fi
        echo "dev-1: slot held by $holder"
    fi
fi

if [[ -n $dry ]]; then
    echo "would flash $image"
    exit 0
fi
command -v picotool >/dev/null || { echo "picotool not found" >&2; exit 1; }
# -f: reboot a running board into BOOTSEL for the load. -v: verify. -x: run it afterwards.
# The .bin is what was checked above, so it is what is loaded; flash is mapped at 0x10000000.
# $SOS_FLASH_SERIAL picks one board when several are connected.
# Upper case, as the board reports it.
ser=()
[[ -n ${SOS_FLASH_SERIAL:-} ]] && ser=(--ser "${SOS_FLASH_SERIAL^^}")
# picotool wants the file first, then its type and offset, then the options that pick and
# reboot the device, together at the end.
picotool load -v -x "$image" -t bin -o 0x10000000 -f "${ser[@]}"
