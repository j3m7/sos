#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The Raspberry Pi boards on USB (vendor 2e8a), one line each: serial, what it is doing (running
# firmware, BOOTSEL, a debug probe), its name in this machine's boards.conf if listed, and its
# serial console device, with the stable /dev/serial/by-id link the board scripts use. Read from
# sysfs: nothing is sent to any board (unlike `picotool info`, which reboots a running one).
#
#   tools/board/connected.sh        `just show-connected-boards`
#
# Exit 0, also with no board (it says so); 1 only when sysfs can't be read.
# SOS_USB_DEVICES: another directory in place of /sys/bus/usb/devices (the tests' stand-in).

# boards_serials and board_name[]: set by tools/board/boards.sh, sourced below.
# shellcheck disable=SC2154
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
devices=${SOS_USB_DEVICES:-/sys/bus/usb/devices}
[[ -d $devices ]] || { echo "connected: no $devices" >&2; exit 1; }

# shellcheck source=/dev/null
. "$root/tools/board/boards.sh"
boards_load

mode_of() {         # mode_of <idProduct>
    case $1 in
    0009) echo "running" ;;             # the Pico SDK's USB serial: firmware up
    000f) echo "BOOTSEL (RP2350)" ;;
    0003) echo "BOOTSEL (RP2040)" ;;
    000c) echo "debug probe" ;;
    *) echo "product $1" ;;
    esac
}

rows=()
for d in "$devices"/*; do
    [[ -r $d/idVendor && -r $d/serial ]] || continue
    [[ $(tr -d '[:space:]' < "$d/idVendor") == 2e8a ]] || continue
    serial=$(tr -d '[:space:]' < "$d/serial")
    product=$(tr -d '[:space:]' < "$d/idProduct" 2>/dev/null || echo "????")
    name=''; [[ -n ${board_name[${serial^^}]+x} ]] && name=${board_name[${serial^^}]}
    ttys=()
    for t in "$d"/*/tty/*; do [[ -e $t ]] && ttys+=("/dev/$(basename "$t")"); done
    byid=/dev/serial/by-id/usb-Raspberry_Pi_Pico_${serial}-if00
    [[ -e $byid ]] || byid=''
    rows+=("$serial"$'\t'"$(mode_of "$product")"$'\t'"${name:--}"$'\t'"${ttys[*]:--}"$'\t'"${byid:--}")
done

if ((${#rows[@]} == 0)); then
    echo "no Raspberry Pi board on USB (vendor 2e8a)"
    exit 0
fi
{
    printf 'SERIAL\tMODE\tBOARDS.CONF\tCONSOLE\tBY-ID\n'
    printf '%s\n' "${rows[@]}"
} | column -t -s $'\t'
