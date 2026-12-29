#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Write a board's configuration from a provisioning file, over USB with picotool.
#
#   tools/provision.sh [-n] [-s serial] [-f flash-bytes] [-w workdir] [provision.conf]
#
# The firmware image holds no configuration: a board is set up on its console (`setup`) or with
# this. It builds the system settings record on this machine (tools/host/mkconfig.c, with the
# device's own src/core/setrecords.c) and loads it, erasing the five other sectors of settings:
# whatever the board had saved is gone, and so are its SSH host key, its WireGuard key and what it
# opened its encrypted cards with (docs/design/settings-store.md §4). The firmware isn't touched.
# Like flashing, it needs the board on USB; it reboots it into BOOTSEL and back. If it is
# interrupted, run it again.
#
# The record is written unsealed: this machine doesn't have the board's key. An open board
# loads it, stores it sealed at its first boot and writes over the unsealed copy. A console-only
# board (src/core/consoleonly.h) refuses an unsealed record: don't provision one. This would
# replace its settings with a record it won't load, leaving it with none.
#
# Use the source tree the board's firmware was built from: firmware older than the record's
# format ignores it and starts empty.
#
# This machine can't see whether a board is console-only: the marker is in the board's OTP, and
# reading it would mean `picotool otp get`, which reboots a running board. Know the board.
#
# A board listed in this machine's boards.conf gets tools/flash.sh's checks (tools/board/boards.sh)
# when it is named, or when no board is named and it is the one listed board attached: this tree
# must contain its min-image, and a shared board's slot must be the caller's (SOS_BOARD_WHO,
# tools/board/lock.sh), or, for a person at a terminal with SOS_BOARD_WHO unset, is taken for the
# run and given back. SOS_FLASH_NO_LOCK=1 skips the slot check, for emergencies.
#
#   -n  build the file and say where it would go, but don't write it
#   -s  the board's serial (16 hex digits, as `version` and `picotool info` show it); default
#       $SOS_FLASH_SERIAL, the variable `ninja flash` uses. Without one: the one board
#       boards.conf lists that is attached; with a boards.conf and none of its boards attached,
#       refused. With no boards.conf, picotool takes the board that is attached
#   -f  flash size in bytes. A board listed in boards.conf has its size from its type (board =,
#       tools/board/boards.sh: 4 MB for pico2_w, 16 MB for the Plus 2 W), and a -f that
#       differs is refused (docs/design/board-plus2w.md §6.2). Otherwise default 4194304, the
#       Pico 2 W
#   -w  where to put the tool and the image (default: a temporary directory)
#   provision.conf  default: $SOS_PROVISION_FILE, or provision.conf in the source tree
#                   (see provision.conf.example)

# boards_conf, board_serial and board_*[]: set by tools/board/boards.sh, sourced below.
# shellcheck disable=SC2154
set -euo pipefail
umask 077           # the tool, the record and -w's directory: the record holds the passwords
root=$(cd "$(dirname "$0")/.." && pwd)
dry='' flash=$((4 * 1024 * 1024)) flash_given='' work=''
serial=${SOS_FLASH_SERIAL:-}
while getopts "ns:f:w:" opt; do
    case $opt in
    n) dry=1 ;;
    s) serial=$OPTARG ;;
    f) flash=$OPTARG flash_given=1 ;;
    w) work=$OPTARG ;;
    *) sed -n '7p' "$0" >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
# The flash size decides where the record goes (sectors counted from the end): a whole
# number of 4 KB sectors, 4 KB to 16 MB, as the RP2350's flash can be (#565).
# Decimal digits only (no 0x), read as base 10 (a leading 0 isn't octal), and compared as numbers.
if [[ ! $flash =~ ^[0-9]{1,9}$ ]] || ((10#$flash < 4096 || 10#$flash > 16 * 1024 * 1024 ||
                                       10#$flash % 4096)); then
    echo "provision: -f $flash: the flash size in bytes, a multiple of 4096 from 4096 to 16777216" >&2
    exit 2
fi
flash=$((10#$flash))
conf=${1:-${SOS_PROVISION_FILE:-$root/provision.conf}}
[[ -r $conf ]] || { echo "no provisioning file: $conf (copy provision.conf.example)" >&2; exit 1; }
# Upper case, as the board reports it.
serial=${serial^^}
board="the board on USB"
if [[ -n $serial && ! $serial =~ ^[0-9A-F]{16}$ ]]; then
    echo "not a board serial (16 hex digits): $serial" >&2
    exit 2
fi
# shellcheck source=/dev/null
. "$root/tools/board/boards.sh"
boards_target "$serial"
serial=$board_serial
if [[ -n $serial ]]; then
    board="board $serial"
elif boards_present; then
    echo "REFUSED: name the board: -s <serial> or SOS_FLASH_SERIAL=<serial>." >&2
    echo "  This machine lists its boards in $boards_conf, and none of them is" >&2
    echo "  attached. \`version\` on the board's console and \`picotool info\` show the serial." >&2
    exit 3
fi

# A listed board (tools/board/boards.sh, as tools/flash.sh): this tree must contain its
# min-image (firmware that new reads the record this tree writes, and the floor says the board
# runs nothing older), and a shared board's slot must be the caller's. Checked with -n too,
# before anything is built. A slot taken here for a person is given back on the way out.
if [[ -n $serial && -n ${board_name[$serial]+x} ]]; then
    nm=${board_name[$serial]}
    # Where the record goes follows the board's flash size, from its type: a 4 MB record on a
    # 16 MB board would land mid-flash, unread (#565, board-plus2w.md §6.2).
    type_flash=$(board_flash_bytes "${board_type[$serial]}")
    if [[ -n $flash_given ]] && ((flash != type_flash)); then
        echo "$nm: REFUSED. -f $flash, but this board is ${board_type[$serial]} (board in" >&2
        echo "  $boards_conf), whose flash is $type_flash bytes. A build for another board?" >&2
        echo "  \`ninja provision\` passes its build's size: use the build for this board." >&2
        exit 3
    fi
    flash=$type_flash
    echo "$nm: ${board_type[$serial]}, $flash bytes of flash"
    if [[ -n ${board_min[$serial]} ]]; then
        if ! head=$(git -C "${SOS_FLASH_GIT:-$root}" rev-parse --verify -q 'HEAD^{commit}'); then
            echo "$nm: REFUSED. $root is not a git checkout, so whether it contains" >&2
            echo "  min-image ${board_min[$serial]} can't be checked." >&2
            exit 3
        fi
        board_check_commit "$head" "this tree (the record)"
    fi
    if [[ -n $dry ]]; then
        board_check_slot take dry
    else
        trap 'board_release' EXIT
        trap 'exit 130' HUP INT TERM
        board_check_slot take
    fi
fi

if [[ -z $work ]]; then
    work=$(mktemp -d)
    trap 'board_release; rm -rf "$work"' EXIT      # the image holds the Wi-Fi password
fi
mkdir -p "$work"

# SOS_BOARD_PLUS2=0: mkconfig checks only the card-detect pin, on GPIO0-29, where the board
# families' pin tables agree (core/pins.h). The Adalogger's defines: the same record
# serves every carrier, and the card-detect check is moot with none. Lua and mail only label heap
# use in core/heaptag.c, which the roots file's parser is built with.
${HOSTCC:-cc} -std=c11 -D_POSIX_C_SOURCE=200809L -DSOS_BOARD_PLUS2=0 \
    -DSOS_CARRIER_ADALOGGER=1 -DSOS_HAVE_FILES=1 -DSOS_HAVE_LUA=0 -DSOS_HAVE_MAIL=0 -DSOS_HAVE_IRC=0 -DSOS_HAVE_NATIVE=0 -DSOS_HAVE_PYTHON=0 -DSOS_HAVE_AP=0 -DSOS_HAVE_FORWARD=0 -O1 -Wall -Wextra -I"$root/src" \
    -I"$root/tools/host" \
    -o "$work/sos-mkconfig" "$root/tools/host/mkconfig.c" "$root/src/core/config.c" \
    "$root/src/core/setrec.c" "$root/src/core/settab.c" \
    "$root/src/core/setrecords.c" "$root/src/core/pins.c" \
    "$root/src/time/timeconv.c" "$root/src/core/sensors.c" "$root/src/time/tzbundle.c" \
    "$root/src/time/tzrule.c" "$root/tools/host/hostsha256.c" "$root/src/tls/certbundle.c" \
    "$root/src/core/heaptag.c"
"$work/sos-mkconfig" "$conf" "$work/settings.uf2" "$flash" "$root/tz/zones.bundle"

# The settings are in two groups of three 4 KB sectors, 7 to 9 and 1 to 3 from the end of flash
# (SETREC_SECTOR_FROM_END in src/core/setrecords.h). The three between them hold the board's root
# secret, the count of wrong passwords and the reset history: they aren't in the file. Flash is
# mapped at 0x10000000.
low=$(printf '0x%08x' $((0x10000000 + flash - 9 * 4096)))
high=$(printf '0x%08x' $((0x10000000 + flash - 3 * 4096)))
if [[ -n $dry ]]; then
    echo "would load the settings, 12288 bytes each at $low and at $high, on $board"
    exit 0
fi
command -v picotool >/dev/null || { echo "picotool not found" >&2; exit 1; }
# -f: reboot a running board into BOOTSEL for the load, and back afterwards. load.sh names the board (--ser).
# picotool wants the file and type first, then the options that pick and reboot it.
# load(): a board that is slow to reboot is waited for, and "provisioned" is said only of a real load.
# shellcheck source=/dev/null
. "$root/tools/board/load.sh"
load -v --ignore-partitions "$work/settings.uf2" -t uf2 -f
# picotool restarts the board only if it was the one that put it in BOOTSEL, in the same run: not
# after a second load, nor a board that was in BOOTSEL already.
[[ $load_said == *"asked to reboot back into application mode"* ]] || picotool reboot "${ser[@]}" || {
    echo "provision: the configuration was written to $board, but it couldn't be restarted:" \
        "unplug it and plug it in again" >&2
    exit 1
}
echo "provisioned $board from $conf; it restarts with this configuration"
echo "note: roots approved before are not any more, unless the file's roots_file names that file"
echo "note: this made the board a new owner: SD cards it encrypted before are now locked"
echo "      (readable only with the key shown when each was formatted)"
echo "      and a WireGuard tunnel must be set up again ('wg setup'), with a new key"
echo "note: its SSH host key is new too: ssh refuses it until the old one is removed (ssh-keygen -R)"
