#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The boards this machine flashes, from its boards.conf, and the checks each one asks for:
# shared by tools/flash.sh, tools/provision.sh and tools/board/lock.sh (sourced), and by the
# Python board scripts (run as a command). docs/development.md, "Boards and board slots".
#
# The file belongs to the machine, not to a checkout: $SOS_BOARDS_CONF, else
# ${XDG_CONFIG_HOME:-~/.config}/sos/boards.conf. A section per board, by the serial `version`
# and `picotool info` show; every field is optional:
#
#   [0123456789ABCDEF]
#   name        = bench     # what the slot, messages and --board call it (default: the serial)
#   shared      = yes       # several people or agents use it: the slot lock applies (default no)
#   min-image   = v0.3.0    # images must contain this commit or tag (default: no floor)
#   development = yes       # a public development key is expected here (default no)
#   key         = <hash>    # an accepted key: the SHA-256 `bootkey` prints, 64 hex digits;
#   key         = <hash>    #   one line per key
#   open        = yes       # instead of keys: takes any image, nothing checked
#   host        = sos2      # its SSH address, for the board scripts (tools/board/boardio.py);
#                           #   needed when the file lists several boards (default: sos)
#   board       = pico2_w   # its PICO_BOARD (cmake/board.cmake): pico2_w (the default) or
#                           #   pimoroni_pico_plus2_w_rp2350. An image built for another
#                           #   board is refused, and provision.sh takes the flash size from it
#
# No file: no key check, no lock, no floor; a fresh clone needs nothing. With a file, every
# board flashed must have a section, and its keys (or `open`) say what it accepts.
#
# Sourced, the functions below print why and exit the calling script with 3 (refused) or 1
# (can't check). The caller sets $root (the source tree).
#
#   boards_load                     read the file (once); exit 1 on a mistake in it
#   boards_target <serial or "">    sets $board_serial: the serial named, or, with none named,
#                                   the one listed board attached (two: refused). Empty when
#                                   neither. Says which board and why.
#   board_check_image <image>       the image is built for the board's type (its pico_board,
#                                   read with picotool; refused when it can't be read), contains
#                                   the board's min-image commit (and, a release image, is the
#                                   release it says it is), and, on a shared board, is not a burn
#                                   image or a console-only-forced one
#   board_flash_bytes <type>        the flash size of a board type, in bytes
#   board_release_tag <describe>    true when it is exactly vX.Y.Z or vX.Y.Z-rc.N (the release
#                                   gate's rule, tools/release/gate.sh)
#   board_check_tag <tag> <commit> <name>  a release image's tag is here, names its commit, and
#                                   is on origin/main (or origin/release/vX.Y for a patch)
#   board_check_commit <commit> <what>  the commit contains the board's min-image,
#                                       and can read the settings the board has
#   board_check_slot [take]         a shared board's slot is the caller's; with `take`, a person
#                                   at a terminal with no SOS_BOARD_WHO gets it for the run
#                                   ($board_took=1: the caller releases it with board_release)
#
# As a command:
#   tools/board/boards.sh list             serial, name, shared, development, min-image, host,
#                                          board (tabs)
#   tools/board/boards.sh default          the name of the one shared board; exit 3 if not one
#   tools/board/boards.sh serial <name>    a board's serial by name (or serial); exit 3 if unlisted
#
# Attached: a USB device whose serial is listed, read from /sys/bus/usb/devices/*/serial
# ($SOS_USB_DEVICES; the tests' stand-in). Reading sysfs doesn't touch the board, unlike
# `picotool info -f`, which would reboot a running one.
#
# Environment: SOS_FLASH_GIT (the repository commits are looked up in; default $root),
# SOS_FLASH_PICOTOOL (another picotool, for the image's board; the tests' stand-in),
# SOS_FLASH_NO_LOCK=1 (skip the slot check, for emergencies), SOS_FLASH_SPECIAL_IMAGE=1 (allow a
# burn or console-only-forced image, for docs/otp/dev-1/RUNBOOK.md), SOS_BOARD_WHO (the name
# the slot is held under).

boards_conf=${SOS_BOARDS_CONF:-${XDG_CONFIG_HOME:-$HOME/.config}/sos/boards.conf}
boards_serials=()
declare -A board_name=() board_shared=() board_dev=() board_min=() board_keys=() board_open=()
declare -A board_host=() board_type=()
boards_loaded='' board_serial='' board_took=''

# A mistake in the file: nothing in it is trusted.
boards_bad() {      # boards_bad <line number> <why>
    echo "boards: $boards_conf line $1: $2" >&2
    exit 1
}

boards_load() {
    [[ -n $boards_loaded ]] && return 0
    boards_loaded=1
    [[ -e $boards_conf ]] || return 0
    [[ -r $boards_conf ]] || { echo "boards: can't read $boards_conf" >&2; exit 1; }
    local line n=0 s='' k v
    declare -A names=()
    while IFS= read -r line || [[ -n $line ]]; do
        n=$((n + 1))
        line=${line%%#*}
        [[ $line =~ ^[[:space:]]*$ ]] && continue
        if [[ $line =~ ^[[:space:]]*\[([0-9a-fA-F]{16})\][[:space:]]*$ ]]; then
            s=${BASH_REMATCH[1]^^}
            [[ -z ${board_name[$s]+x} ]] || boards_bad $n "board $s has a second section"
            boards_serials+=("$s")
            board_name[$s]=$s board_shared[$s]=no board_dev[$s]=no board_min[$s]=''
            board_keys[$s]='' board_open[$s]=no board_host[$s]='' board_type[$s]=pico2_w
            continue
        fi
        [[ $line =~ ^[[:space:]]*([a-z-]+)[[:space:]]*=[[:space:]]*([^[:space:]]+)[[:space:]]*$ ]] ||
            boards_bad $n "not a [serial] line (16 hex digits) nor 'field = value'"
        k=${BASH_REMATCH[1]} v=${BASH_REMATCH[2]}
        [[ -n $s ]] || boards_bad $n "'$k' before the first [serial] line belongs to no board"
        case $k in
        name)
            [[ $v =~ ^[A-Za-z0-9._-]+$ ]] || boards_bad $n "name: letters, digits, . _ - only"
            board_name[$s]=$v ;;
        shared | development | open)
            [[ $v == yes || $v == no ]] || boards_bad $n "$k: yes or no"
            case $k in
            shared) board_shared[$s]=$v ;;
            development) board_dev[$s]=$v ;;
            open) board_open[$s]=$v ;;
            esac ;;
        min-image)
            [[ $v =~ ^[A-Za-z0-9._/-]+$ ]] || boards_bad $n "min-image: a commit or a tag"
            board_min[$s]=$v ;;
        key)
            [[ $v =~ ^[0-9a-fA-F]{64}$ ]] || boards_bad $n "key: a key hash, 64 hex digits"
            board_keys[$s]+="${v,,} " ;;
        host)
            [[ $v =~ ^[A-Za-z0-9._@:-]+$ ]] ||
                boards_bad $n "host: an SSH address (host, user@host or an IP address)"
            board_host[$s]=$v ;;
        board)
            board_flash_bytes "$v" >/dev/null ||
                boards_bad $n "board: pico2_w or pimoroni_pico_plus2_w_rp2350 (cmake/board.cmake)"
            board_type[$s]=$v ;;
        *) boards_bad $n "unknown field '$k' (name, shared, min-image, development, key, open, host, board)" ;;
        esac
    done < "$boards_conf"
    for s in "${boards_serials[@]}"; do
        if [[ ${board_open[$s]} == yes && -n ${board_keys[$s]} ]]; then
            echo "boards: $boards_conf lists board $s as open and with keys; it can't be both" >&2
            exit 1
        fi
        [[ -z ${names[${board_name[$s]}]+x} ]] ||
            { echo "boards: $boards_conf names two boards ${board_name[$s]}" >&2; exit 1; }
        names[${board_name[$s]}]=1
    done
}

boards_present() { boards_load; [[ -e $boards_conf ]]; }

# The flash size of a board type (PICO_BOARD, as cmake/board.cmake lists them), in bytes; false
# for a type that isn't one.
board_flash_bytes() {
    case $1 in
    pico2_w) echo $((4 * 1024 * 1024)) ;;
    pimoroni_pico_plus2_w_rp2350) echo $((16 * 1024 * 1024)) ;;
    *) return 1 ;;
    esac
}

# The image is built for the board's type (docs/design/board-plus2w.md §6.2): the SDK puts
# PICO_BOARD in every image's binary info, which `picotool info -l` shows as pico_board. A Pico 2
# W image on a Plus 2 W would look for its flash stores at the 4 MB mark, find them erased, and
# make a second root secret there; the other way round, an image too big for the chip. Fails
# closed: an image whose board can't be read is refused, never taken as the right one.
board_check_type() {        # board_check_type <image> <name shown>
    local image=$1 shown=$2 nm=${board_name[$board_serial]} want=${board_type[$board_serial]}
    local pt=${SOS_FLASH_PICOTOOL:-picotool} info status=0 got
    if ! command -v "$pt" >/dev/null; then
        echo "$nm: REFUSED. picotool ($pt) isn't installed, so the board $shown is built for" >&2
        echo "  can't be checked (it must be $want)." >&2
        exit 3
    fi
    info=$("$pt" info "$image" -l 2>&1) || status=$?
    got=$(sed -n 's/^ *pico_board: *//p' <<<"$info" | head -1)
    got=${got%%[[:space:]]*}
    if [[ $status -ne 0 || -z $got ]]; then
        local why="no pico_board line"
        [[ $status -ne 0 ]] && why="picotool failed: $(grep -m1 . <<<"$info" || true)"
        echo "$nm: REFUSED. The board $shown is built for can't be read" >&2
        echo "  (picotool info -l: $why), so it can't be checked against this board's" >&2
        echo "  type, $want (board in $boards_conf). Give the build's sos.bin, an SOS image" >&2
        echo "  built with the SDK's binary info." >&2
        exit 3
    fi
    if [[ $got != "$want" ]]; then
        echo "$nm: REFUSED. $shown is built for $got, and this board is $want" >&2
        echo "  (board in $boards_conf). Build it for this board (PICO_BOARD=$want; for the" >&2
        echo "  Plus 2 W, \`just build plus2w-release\`), or name the right board." >&2
        exit 3
    fi
    echo "$nm: image built for $got, this board's type"
}

# The serial of a listed board, by serial or name; empty when unlisted.
boards_find() {
    local s
    boards_load
    for s in "${boards_serials[@]}"; do
        if [[ $s == "${1^^}" || ${board_name[$s]} == "$1" ]]; then
            echo "$s"
            return 0
        fi
    done
    return 1
}

# The listed boards attached, by their USB serial.
boards_attached() {
    local f v
    for f in "${SOS_USB_DEVICES:-/sys/bus/usb/devices}"/*/serial; do
        [[ -r $f ]] || continue
        v=$(tr -d '[:space:]' < "$f" 2>/dev/null)
        [[ -n ${board_name[$v]+x} ]] && echo "$v"
    done | sort -u
}

boards_target() {
    local s=${1:-} found=()
    boards_load
    board_serial=''
    s=${s^^}
    if [[ -n $s ]]; then
        board_serial=$s
        [[ -n ${board_name[$s]+x} ]] && echo "${board_name[$s]}: board $s named"
        return 0
    fi
    mapfile -t found < <(boards_attached)
    if [[ ${#found[@]} -gt 1 ]]; then
        echo "boards: REFUSED. Name the board: SOS_FLASH_SERIAL=<serial>. Attached and listed" >&2
        echo "  in $boards_conf: ${found[*]}" >&2
        exit 3
    fi
    if [[ ${#found[@]} -eq 1 ]]; then
        board_serial=${found[0]}
        echo "${board_name[$board_serial]}: no board named, and ${board_name[$board_serial]}" \
             "($board_serial) is attached: it is the one"
    fi
}

# The board's floor commit, full; empty when it has none. Exit 1 if it can't be found.
board_floor() {
    local git_dir=${SOS_FLASH_GIT:-$root} min=${board_min[$board_serial]:-} floor
    [[ -n $min ]] || return 0
    if ! floor=$(git -C "$git_dir" rev-parse --verify -q "$min^{commit}"); then
        echo "${board_name[$board_serial]}: min-image $min ($boards_conf) is not a commit or" >&2
        echo "  tag of $git_dir: git fetch?" >&2
        exit 1
    fi
    echo "$floor"
}

board_check_commit() {      # board_check_commit <full commit> <what is built from it>
    local git_dir=${SOS_FLASH_GIT:-$root} floor nm=${board_name[$board_serial]}
    floor=$(board_floor) || exit 1
    [[ -n $floor ]] || return 0
    if ! git -C "$git_dir" merge-base --is-ancestor "$floor" "$1"; then
        echo "$nm: REFUSED. $2 is built from ${1:0:12}, which doesn't contain" >&2
        echo "  ${board_min[$board_serial]} (${floor:0:12}, min-image in $boards_conf): older" >&2
        echo "  firmware can't run on $nm. Merge current main and build again." >&2
        exit 3
    fi
    # The settings changed their format once (docs/design/settings-store.md §7): firmware with
    # src/core/setstore.c finds nothing it can use on a board from before it, which then has no
    # network and no password. The floor says which kind the board is: raised to a commit with that
    # file when the board is changed over, just before its new firmware goes on.
    if git -C "$git_dir" cat-file -e "$1:src/core/setstore.c" 2>/dev/null &&
       ! git -C "$git_dir" cat-file -e "$floor:src/core/setstore.c" 2>/dev/null; then
        echo "$nm: REFUSED. $2 is built from ${1:0:12}, which can't read the settings $nm has:" >&2
        echo "  they are stored another way since the change to three records. The board must be" >&2
        echo "  provisioned again, on purpose: docs/development.md, \"A new settings format\"." >&2
        exit 3
    fi
    echo "$nm: $2 built from ${1:0:12}, which contains ${floor:0:12}"
}

board_release_tag() {
    local n='(0|[1-9][0-9]*)'
    [[ $1 =~ ^v$n\.$n\.$n(-rc\.[1-9][0-9]*)?$ ]]
}

board_check_tag() {         # board_check_tag <tag> <the image's full commit> <the image's name>
    local tag=$1 commit=$2 shown=$3 git_dir=${SOS_FLASH_GIT:-$root} t branch=''
    local nm=${board_name[$board_serial]}
    if ! t=$(git -C "$git_dir" rev-parse --verify -q "refs/tags/$tag^{commit}" 2>/dev/null); then
        echo "$nm: REFUSED. $shown says it is release $tag, a tag not in this checkout" >&2
        echo "  ($git_dir): git fetch --tags, then try again." >&2
        exit 3
    fi
    if [[ $t != "$commit" ]]; then
        echo "$nm: REFUSED. $shown says it is release $tag, built from ${commit:0:12}," >&2
        echo "  but $tag is ${t:0:12}: the image isn't what it says it is." >&2
        exit 3
    fi
    if [[ $tag =~ ^v([0-9]+)\.([0-9]+)\.([1-9][0-9]*)$ ]]; then
        branch=release/v${BASH_REMATCH[1]}.${BASH_REMATCH[2]}
    fi
    if git -C "$git_dir" merge-base --is-ancestor "$t" origin/main 2>/dev/null; then
        echo "$nm: $shown is release $tag, on main"
    elif [[ -n $branch ]] &&
         git -C "$git_dir" merge-base --is-ancestor "$t" "origin/$branch" 2>/dev/null; then
        echo "$nm: $shown is release $tag, on $branch"
    else
        echo "$nm: REFUSED. $shown says it is release $tag, but ${t:0:12} is not on main" >&2
        echo "  (origin/main${branch:+ or origin/$branch}): a release is a tag on main. git fetch?" >&2
        exit 3
    fi
}

board_check_image() {
    local image=$1 git_dir=${SOS_FLASH_GIT:-$root} floor c full marked=true
    local nm=${board_name[$board_serial]} shown=${board_image_name:-$1}   # flash.sh checks a copy
    local versions=() commits=() unknown=()
    board_check_type "$image" "$shown"
    floor=$(board_floor) || exit 1
    if [[ -n $floor ]]; then
        # The version: after "SOS-COMMIT=" (cmake/version.cmake), whatever bytes surround it. An
        # image built before the marker has it bare: then every 12-digit hex run in the image is
        # a candidate, and only those that are commits of this repository count.
        mapfile -t versions < <(grep -aoE 'SOS-COMMIT=[0-9a-f]{12}(-dirty)?' "$image" |
            sed 's/^SOS-COMMIT=//' | sort -u)
        if [[ ${#versions[@]} -eq 0 ]]; then
            marked=false
            mapfile -t versions < <(tr -c '0-9a-z-' '\n' < "$image" |
                grep -xE '[0-9a-f]{12}(-dirty)?' | sort -u)
        fi
        for c in "${versions[@]}"; do
            if full=$(git -C "$git_dir" rev-parse --verify -q "${c%-dirty}^{commit}" 2>/dev/null)
            then
                [[ " ${commits[*]} " == *" $full "* ]] || commits+=("$full")
            else
                unknown+=("${c%-dirty}")
            fi
        done
        if [[ ${#commits[@]} -eq 0 ]] && $marked; then
            echo "$nm: REFUSED. $shown is built from commit ${unknown[*]}, not found in this" >&2
            echo "  checkout ($git_dir): git fetch? It must contain ${floor:0:12}" >&2
            echo "  (min-image in $boards_conf), and that can't be checked without the commit." >&2
            exit 3
        fi
        if [[ ${#commits[@]} -eq 0 ]]; then
            echo "$nm: REFUSED. $shown has no version (SOS-COMMIT=<commit>, from" >&2
            echo "  cmake/version.cmake, nor a commit of this checkout), so whether it contains" >&2
            echo "  ${floor:0:12} (min-image in $boards_conf) can't be checked. Is it an SOS" >&2
            echo "  build? An image built from a branch not fetched here: git fetch, then again." >&2
            exit 3
        fi
        if [[ ${#commits[@]} -ne 1 ]]; then
            echo "$nm: REFUSED. $shown names ${#commits[@]} commits of this repository" >&2
            echo "  (${versions[*]}), so which one it's built from is unclear." >&2
            exit 3
        fi
        # A release image (issue #658): its SOS-VERSION is a release tag exactly, so the tag must
        # be here, name the image's commit, and be on main (or, for a patch release, on its
        # release branch), as the release workflow's gate required.
        local described=()
        mapfile -t described < <(grep -aoE 'SOS-VERSION=[[:alnum:].+-]+' "$image" |
            sed 's/^SOS-VERSION=//' | sort -u)
        if [[ ${#described[@]} -gt 1 ]]; then
            echo "$nm: REFUSED. $shown names ${#described[@]} versions (${described[*]})," >&2
            echo "  so which one it is is unclear." >&2
            exit 3
        fi
        if [[ ${#described[@]} -eq 1 ]] && board_release_tag "${described[0]}"; then
            board_check_tag "${described[0]}" "${commits[0]}" "$shown"
        fi
        board_check_commit "${commits[0]}" "image"
    fi

    # A burn image can write OTP; a console-only-forced one treats the board as console-only.
    # Both say so in `version` (src/shell/shell.c), which is how they are recognised here. Only
    # a shared board refuses them: on your own board you know what you are flashing.
    [[ ${board_shared[$board_serial]} == yes ]] || return 0
    local kind=''
    if grep -aq 'THIS IS THE BURN IMAGE' "$image"; then
        kind='the burn image (SOS_BURN_IMAGE: it can write OTP)'
    elif grep -aq 'THIS IMAGE HAS THE PERMANENT COMMANDS' "$image"; then
        kind='an image with the permanent commands (SOS_PERMANENT_COMMANDS: it can write OTP and end a board)'
    elif grep -aq 'console-only forced' "$image"; then
        kind='a console-only-forced image (SOS_FORCE_CONSOLE_ONLY)'
    fi
    if [[ -n $kind ]]; then
        if [[ -n ${SOS_FLASH_SPECIAL_IMAGE:-} ]]; then
            echo "$nm: $shown is $kind; allowed (SOS_FLASH_SPECIAL_IMAGE is set)" >&2
        else
            echo "$nm: REFUSED. $shown is $kind." >&2
            echo "  Not for everyday use on a shared board. A reused build directory keeps the" >&2
            echo "  option in its cache: configure with -DSOS_BURN_IMAGE=OFF" >&2
            echo "  -DSOS_PERMANENT_COMMANDS=OFF" >&2
            echo "  -DSOS_FORCE_CONSOLE_ONLY=OFF, or use a fresh one. SOS_FLASH_SPECIAL_IMAGE=1" >&2
            echo "  when you mean it (the OTP runbook)." >&2
            exit 3
        fi
    fi
}

# Who a person at a terminal takes the slot as.
board_me() { echo "${USER:-$(id -un)}"; }

board_check_slot() {        # board_check_slot [take] [dry]
    local nm=${board_name[$board_serial]} holder times held exp me lock=$root/tools/board/lock.sh
    [[ ${board_shared[$board_serial]} == yes ]] || return 0
    if [[ -n ${SOS_FLASH_NO_LOCK:-} ]]; then
        echo "$nm: ************************************************************" >&2
        echo "$nm: SLOT NOT CHECKED (SOS_FLASH_NO_LOCK is set). Someone else may be" >&2
        echo "$nm: using the board: \`tools/board/lock.sh status --board $nm\` says who." >&2
        echo "$nm: ************************************************************" >&2
        return 0
    fi
    times=$("$lock" holder --board "$nm" --times 2>/dev/null) || times=
    IFS=$'\t' read -r holder held exp <<< "$times"
    # A person at a terminal who hasn't named a slot: the run takes the board for itself,
    # under their login name, and gives it back at the end. Callers without a terminal
    # (agents, scripts) must hold the slot and say so, as before.
    if [[ ${1:-} == take && -z ${SOS_BOARD_WHO:-} && -t 0 ]]; then
        me=$(board_me)
        if [[ -n $holder && $holder != "$me" ]]; then
            echo "$nm is held by $holder ($held of ${exp:-?} min): try later, or" \
                 "SOS_BOARD_WHO=<that name>" >&2
            exit 3
        fi
        if [[ $holder == "$me" ]]; then
            echo "$nm: slot held by $me"
            return 0
        fi
        if [[ ${2:-} == dry ]]; then
            echo "$nm: the slot is free: this takes it under $me for the run, then gives it back"
            return 0
        fi
        if ! "$lock" take --board "$nm" --who "$me" --expect 10 --note "flash.sh" >/dev/null 2>&1
        then
            echo "$nm is free, but others are waiting for it (tools/board/lock.sh status" \
                 "--board $nm): try later" >&2
            exit 3
        fi
        board_took=1
        echo "$nm: slot taken under $me for this run"
        return 0
    fi
    if [[ -z $holder ]]; then
        echo "$nm: REFUSED. Nobody holds $nm's slot. Take it first:" >&2
        echo "  tools/board/lock.sh take --board $nm --who <name> --expect <time> --note <test> --pr <n>;" >&2
        echo "  then SOS_BOARD_WHO=<name>" >&2
        exit 3
    fi
    if [[ ${SOS_BOARD_WHO:-} != "$holder" ]]; then
        echo "$nm: REFUSED. $nm's slot is held by \"$holder\"" >&2
        echo "  (SOS_BOARD_WHO is \"${SOS_BOARD_WHO:-}\"). Wait for it, or set" >&2
        echo "  SOS_BOARD_WHO to the name you hold it under. SOS_FLASH_NO_LOCK=1 overrides," >&2
        echo "  for emergencies." >&2
        exit 3
    fi
    echo "$nm: slot held by $holder"
}

# Gives back a slot board_check_slot took. Safe to call when it took none.
board_release() {
    [[ -n $board_took ]] || return 0
    board_took=''
    "$root/tools/board/lock.sh" release --board "${board_name[$board_serial]}" --who "$(board_me)" \
        >/dev/null 2>&1 &&
        echo "${board_name[$board_serial]}: slot given back"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    set -euo pipefail
    root=$(cd "$(dirname "$0")/../.." && pwd)
    boards_load
    case ${1:-} in
    list)
        for s in "${boards_serials[@]}"; do
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$s" "${board_name[$s]}" "${board_shared[$s]}" \
                "${board_dev[$s]}" "${board_min[$s]}" "${board_host[$s]}" "${board_type[$s]}"
        done ;;
    default)
        shared=()
        for s in "${boards_serials[@]}"; do
            [[ ${board_shared[$s]} == yes ]] && shared+=("${board_name[$s]}")
        done
        [[ ${#shared[@]} -eq 1 ]] || exit 3
        echo "${shared[0]}" ;;
    serial)
        [[ -n ${2:-} ]] || { echo "usage: $0 serial <name>" >&2; exit 2; }
        boards_find "$2" || exit 3 ;;
    *)
        sed -n '/^#   tools\/board\/boards.sh list/,/^#   tools\/board\/boards.sh serial/p' "$0" |
            sed 's/^# \{0,1\}//' >&2
        exit 2 ;;
    esac
fi
