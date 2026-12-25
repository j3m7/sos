#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# `picotool load` for a board that may be slow to reboot into BOOTSEL: sourced by tools/flash.sh
# and tools/provision.sh. The caller sets $work (a directory for picotool's output), $serial (the
# board's, or empty: picotool takes the one attached, and a late one isn't waited for). This sets
# ser, picotool's options that name the board. load() ends the calling script when the load failed.
# After it, $load_said is what picotool said, on one line.

# shellcheck disable=SC2154
ser=()
[[ -n $serial ]] && ser=(--ser "${serial^^}")   # upper case, as the board reports it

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
    local status st
    rm -f "$work/load.log"
    picotool load "$@" "${ser[@]}" | tee "$work/load.log"
    st=("${PIPESTATUS[@]}")
    status=${st[0]}
    load_said=$(tr -s '[:space:]' ' ' < "$work/load.log")   # picotool wraps its lines
    if [[ $load_said == *"Loading into "* ]]; then
        [[ $status -eq 0 ]] || exit "$status"
        return 0
    fi
    if [[ ${st[1]} -ne 0 ]]; then
        echo "load: picotool's output couldn't be kept in $work/load.log, so whether it loaded" \
            "isn't known (picotool's status: $status). Look at the board, then run this again." >&2
        exit 1
    fi
    [[ $status -eq 0 || $load_said == *"Despite the reboot attempt, no accessible"* ]] || exit "$status"
    return 1
}

# load <options...>: load_once, and once more if the board came up too late.
# The tests' settings, in seconds: SOS_FLASH_BOOTSEL_WAIT, how long to wait for it, and
# SOS_FLASH_BOOTSEL_SETTLE, the pause before the second load (their board is a file: no udev).
load() {
    local end
    load_once "$@" && return
    if [[ -z $serial ]]; then
        echo "load: picotool ended without loading: the board wasn't in BOOTSEL in time." \
            "Nothing was written." >&2
        exit 1
    fi
    echo "load: picotool stopped looking for the board before it wrote anything; waiting for" \
        "${serial^^} in BOOTSEL"
    end=$((SECONDS + ${SOS_FLASH_BOOTSEL_WAIT:-20}))
    until in_bootsel; do
        if ((SECONDS >= end)); then
            echo "load: ${serial^^} didn't show up in BOOTSEL. Nothing was written." >&2
            exit 1
        fi
        sleep 0.5
    done
    sleep "${SOS_FLASH_BOOTSEL_SETTLE:-1}"      # udev: until this user may open it
    echo "load: it is there now; loading once more"
    load_once "$@" && return
    echo "load: picotool didn't find it again. Nothing was written." >&2
    exit 1
}
