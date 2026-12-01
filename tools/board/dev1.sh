#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# dev-1's own checks, shared by tools/flash.sh and tools/provision.sh (#478). Sourced, not run:
# each function prints why and exits the calling script with 3 (refused) or 1 (can't check).
# The caller sets $root (the source tree).
#
#   dev1_is_target <serial or "">   0 when the command would reach dev-1, and says why: the
#                                   serial is dev-1's, or no serial is named and dev-1 is
#                                   attached (picotool would take whichever board is there).
#   dev1_check_image <image>        the image is built from a commit that contains the floor
#                                   (tools/board/min-image), and is not a burn image or a
#                                   console-only-forced one. A release image (SOS-VERSION a
#                                   release tag exactly): the tag is here, names the image's
#                                   commit, and is on origin/main (a patch release: or on
#                                   origin/release/vX.Y). min-image may name a tag.
#   dev1_check_commit <commit> <what>  the commit contains the floor.
#   dev1_check_slot                 the caller holds dev-1's slot under $SOS_BOARD_WHO.
#
# Attached: a USB device whose serial is dev-1's, read from /sys/bus/usb/devices/*/serial
# ($SOS_USB_DEVICES; the test's stand-in). Reading sysfs doesn't touch the board, unlike
# `picotool info -f`, which would reboot a running one.
#
# Environment: SOS_FLASH_GIT (the repository commits are looked up in; default $root),
# SOS_FLASH_MIN_IMAGE (default tools/board/min-image), SOS_FLASH_NO_LOCK=1 (skip the slot
# check, for emergencies), SOS_FLASH_SPECIAL_IMAGE=1 (allow a burn or console-only-forced image,
# for docs/otp/dev-1/RUNBOOK.md).

dev1_serial=F94525FD61D9A1CC

dev1_is_target() {
    local s=${1:-} f
    s=${s^^}
    if [[ -n $s ]]; then
        [[ $s == "$dev1_serial" ]] || return 1
        echo "dev-1: board $dev1_serial named: its checks apply"
        return 0
    fi
    for f in "${SOS_USB_DEVICES:-/sys/bus/usb/devices}"/*/serial; do
        [[ -r $f ]] || continue
        if [[ $(tr -d '[:space:]' < "$f" 2>/dev/null) == "$dev1_serial" ]]; then
            echo "dev-1: no board named, and dev-1 ($dev1_serial) is attached: its checks apply"
            return 0
        fi
    done
    return 1
}

# The floor commit, full, or exit 1.
dev1_floor() {
    local git_dir=${SOS_FLASH_GIT:-$root}
    local min_file=${SOS_FLASH_MIN_IMAGE:-$root/tools/board/min-image} floor
    floor=$(sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$min_file" 2>/dev/null | head -1)
    if [[ -z $floor ]] || ! floor=$(git -C "$git_dir" rev-parse --verify -q "$floor^{commit}"); then
        echo "dev-1: can't read the minimum image commit from $min_file" >&2
        exit 1
    fi
    echo "$floor"
}

dev1_check_commit() {       # dev1_check_commit <full commit> <what is built from it>
    local git_dir=${SOS_FLASH_GIT:-$root} floor
    floor=$(dev1_floor) || exit 1
    if ! git -C "$git_dir" merge-base --is-ancestor "$floor" "$1"; then
        echo "dev-1: REFUSED. $2 is built from ${1:0:12}, which doesn't contain" >&2
        echo "  ${floor:0:12} (tools/board/min-image): older firmware can't read dev-1's saved" >&2
        echo "  configuration. Merge current main and build again." >&2
        exit 3
    fi
    echo "dev-1: $2 built from ${1:0:12}, which contains ${floor:0:12}"
}

# True when <describe> is a release tag exactly: vMAJOR.MINOR.PATCH or -rc.N, nothing after it
# (an image between tags, "v0.1.0-3-g<commit>", or "-dirty", is checked by its commit only).
dev1_release_tag() {
    local n='(0|[1-9][0-9]*)'
    [[ $1 =~ ^v$n\.$n\.$n(-rc\.[1-9][0-9]*)?$ ]]
}

dev1_check_tag() {          # dev1_check_tag <tag> <the image's full commit> <the image's name>
    local tag=$1 commit=$2 shown=$3 git_dir=${SOS_FLASH_GIT:-$root} t branch=''
    if ! t=$(git -C "$git_dir" rev-parse --verify -q "refs/tags/$tag^{commit}" 2>/dev/null); then
        echo "dev-1: REFUSED. $shown says it is release $tag, a tag not in this checkout" >&2
        echo "  ($git_dir): git fetch --tags, then try again." >&2
        exit 3
    fi
    if [[ $t != "$commit" ]]; then
        echo "dev-1: REFUSED. $shown says it is release $tag, built from ${commit:0:12}," >&2
        echo "  but $tag is ${t:0:12}: the image isn't what it says it is." >&2
        exit 3
    fi
    if [[ $tag =~ ^v([0-9]+)\.([0-9]+)\.([1-9][0-9]*)$ ]]; then
        branch=release/v${BASH_REMATCH[1]}.${BASH_REMATCH[2]}
    fi
    if git -C "$git_dir" merge-base --is-ancestor "$t" origin/main 2>/dev/null; then
        echo "dev-1: $shown is release $tag, on main"
    elif [[ -n $branch ]] &&
         git -C "$git_dir" merge-base --is-ancestor "$t" "origin/$branch" 2>/dev/null; then
        echo "dev-1: $shown is release $tag, on $branch"
    else
        echo "dev-1: REFUSED. $shown says it is release $tag, but ${t:0:12} is not on main" >&2
        echo "  (origin/main${branch:+ or origin/$branch}): a release is a tag on main. git fetch?" >&2
        exit 3
    fi
}

dev1_check_image() {
    local image=$1 git_dir=${SOS_FLASH_GIT:-$root} floor c full marked=true
    local shown=${dev1_image_name:-$1}         # the name to say: flash.sh checks a copy (#565)
    local versions=() commits=() unknown=()
    floor=$(dev1_floor) || exit 1
    # The version: after "SOS-COMMIT=" (cmake/version.cmake), whatever bytes surround it. An
    # image built before the marker has it bare: then every 12-digit hex run in the image is a
    # candidate, and only those that are commits of this repository count.
    mapfile -t versions < <(grep -aoE 'SOS-COMMIT=[0-9a-f]{12}(-dirty)?' "$image" |
        sed 's/^SOS-COMMIT=//' | sort -u)
    if [[ ${#versions[@]} -eq 0 ]]; then
        marked=false
        mapfile -t versions < <(tr -c '0-9a-z-' '\n' < "$image" |
            grep -xE '[0-9a-f]{12}(-dirty)?' | sort -u)
    fi
    for c in "${versions[@]}"; do
        if full=$(git -C "$git_dir" rev-parse --verify -q "${c%-dirty}^{commit}" 2>/dev/null); then
            [[ " ${commits[*]} " == *" $full "* ]] || commits+=("$full")
        else
            unknown+=("${c%-dirty}")
        fi
    done
    if [[ ${#commits[@]} -eq 0 ]] && $marked; then
        echo "dev-1: REFUSED. $shown is built from commit ${unknown[*]}, not found in this" >&2
        echo "  checkout ($git_dir): git fetch? It must contain ${floor:0:12}" >&2
        echo "  (tools/board/min-image), and that can't be checked without the commit." >&2
        exit 3
    fi
    if [[ ${#commits[@]} -eq 0 ]]; then
        echo "dev-1: REFUSED. $shown has no version (SOS-COMMIT=<commit>, from" >&2
        echo "  cmake/version.cmake, nor a commit of this checkout), so whether it contains" >&2
        echo "  ${floor:0:12} (tools/board/min-image) can't be checked. Is it an SOS build?" >&2
        echo "  An image built from a branch not fetched here: git fetch, then try again." >&2
        exit 3
    fi
    if [[ ${#commits[@]} -ne 1 ]]; then
        echo "dev-1: REFUSED. $shown names ${#commits[@]} commits of this repository" >&2
        echo "  (${versions[*]}), so which one it's built from is unclear." >&2
        exit 3
    fi
    # A release image (issue #658): its SOS-VERSION is a release tag exactly, so the tag must be
    # here, name the image's commit, and be on main (or, for a patch release, on its release
    # branch), as the release workflow's gate required.
    local described=()
    mapfile -t described < <(grep -aoE 'SOS-VERSION=[[:alnum:].+-]+' "$image" |
        sed 's/^SOS-VERSION=//' | sort -u)
    if [[ ${#described[@]} -gt 1 ]]; then
        echo "dev-1: REFUSED. $shown names ${#described[@]} versions (${described[*]})," >&2
        echo "  so which one it is is unclear." >&2
        exit 3
    fi
    if [[ ${#described[@]} -eq 1 ]] && dev1_release_tag "${described[0]}"; then
        dev1_check_tag "${described[0]}" "${commits[0]}" "$shown"
    fi
    dev1_check_commit "${commits[0]}" "image"

    # A burn image can write OTP; a console-only-forced one treats dev-1 as console-only. Both
    # say so in `version` (src/shell/shell.c), which is how they are recognised here.
    local kind=''
    if grep -aq 'THIS IS THE BURN IMAGE' "$image"; then
        kind='the burn image (SOS_BURN_IMAGE: it can write OTP)'
    elif grep -aq 'console-only forced' "$image"; then
        kind='a console-only-forced image (SOS_FORCE_CONSOLE_ONLY)'
    fi
    if [[ -n $kind ]]; then
        if [[ -n ${SOS_FLASH_SPECIAL_IMAGE:-} ]]; then
            echo "dev-1: $shown is $kind; allowed (SOS_FLASH_SPECIAL_IMAGE is set)" >&2
        else
            echo "dev-1: REFUSED. $shown is $kind." >&2
            echo "  Not for everyday use on dev-1. A reused build directory keeps the option in" >&2
            echo "  its cache: configure with -DSOS_BURN_IMAGE=OFF -DSOS_FORCE_CONSOLE_ONLY=OFF, or" >&2
            echo "  use a fresh one. SOS_FLASH_SPECIAL_IMAGE=1 when you mean it (the OTP runbook)." >&2
            exit 3
        fi
    fi
}

dev1_check_slot() {
    local holder
    if [[ -n ${SOS_FLASH_NO_LOCK:-} ]]; then
        echo "dev-1: ************************************************************" >&2
        echo "dev-1: SLOT NOT CHECKED (SOS_FLASH_NO_LOCK is set). Someone else may be" >&2
        echo "dev-1: using the board: \`tools/board/lock.sh status\` says who." >&2
        echo "dev-1: ************************************************************" >&2
        return 0
    fi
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
}
