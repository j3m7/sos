#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Add a board to this machine's boards.conf, or change or remove one, by answering questions:
# which board (the Raspberry Pi devices on USB are offered), its name, type, SSH address,
# whether it is shared, whether it expects a development key, its image floor, and the keys it
# accepts (the development keys by one letter, others by hash) or that it is open. The fields
# are tools/board/boards.sh's; docs/development.md, "Boards and board slots".
#
#   tools/setup-boards.sh [<serial or name>]    default: asks, offering the boards attached
#
# The file is $SOS_BOARDS_CONF, else ${XDG_CONFIG_HOME:-~/.config}/sos/boards.conf. Only the
# board's own section is rewritten; the rest of the file, comments included, stays as it is.
# The result is parsed with boards.sh before it replaces the file. Needs a terminal.

# boards_conf, boards_serials and board_*[]: set by tools/board/boards.sh, sourced below.
# shellcheck disable=SC2154
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
[[ $# -le 1 ]] || { sed -n '11p' "$0" >&2; exit 2; }
[[ -t 0 ]] || { echo "setup-boards: needs a terminal to ask its questions" >&2; exit 2; }

# shellcheck source=/dev/null
. "$root/tools/board/boards.sh"
boards_load        # exits 1, naming the line, on a mistake in the file

say() { printf '%s\n' "$@"; }

# ask <var> <prompt> [<default>]: a line, edited with readline; empty takes the default.
ask() {
    local -n _v=$1
    local prompt=$2 default=${3:-}
    [[ -z $default ]] || prompt="$prompt [$default]"
    read -rep "$prompt: " _v
    [[ -n $_v ]] || _v=$default
}

yes_no() {          # yes_no <prompt> [default: y, n, yes or no]
    local answer default=${2:-n}
    default=${default:0:1}
    read -rp "$1 [$( [[ $default == y ]] && echo Y/n || echo y/N)] " answer
    answer=${answer:-$default}
    [[ $answer =~ ^([yY]|[yY][eE][sS])$ ]]
}

# The Raspberry Pi devices on USB (vendor 2e8a), by serial: a board in BOOTSEL or running.
attached() {
    local d v
    for d in "${SOS_USB_DEVICES:-/sys/bus/usb/devices}"/*; do
        [[ -r $d/serial ]] || continue
        if [[ -r $d/idVendor ]]; then
            v=$(tr -d '[:space:]' < "$d/idVendor"); [[ $v == 2e8a ]] || continue
        fi
        v=$(tr -d '[:space:]' < "$d/serial")
        [[ $v =~ ^[0-9a-fA-F]{16}$ ]] && echo "${v^^}"
    done | sort -u
}

pick='' name='' type='' host='' min='' v=''
say "This machine's boards: $boards_conf" ""
if ((${#boards_serials[@]} > 0)); then
    for s in "${boards_serials[@]}"; do
        printf '  %s  %-12s %s%s%s\n' "$s" "${board_name[$s]}" "${board_type[$s]}" \
            "$( [[ ${board_shared[$s]} == yes ]] && echo ', shared')" \
            "$( [[ ${board_open[$s]} == yes ]] && echo ', open')"
    done
else
    say "  (none listed yet)"
fi
mapfile -t usb < <(attached)
new=()
for s in "${usb[@]}"; do [[ -n ${board_name[$s]+x} ]] || new+=("$s"); done
if ((${#usb[@]} > 0)); then
    say "" "On USB now:"
    for i in "${!usb[@]}"; do
        s=${usb[i]}
        printf '  %d) %s  %s\n' "$((i + 1))" "$s" "$( [[ -n ${board_name[$s]+x} ]] && echo "(listed: ${board_name[$s]})" || echo "(not listed)")"
    done
fi
echo

# Which board: a number from the USB list, a serial, or a listed board's name.
serial=''
if [[ -n ${1:-} ]]; then
    pick=$1
else
    default=''; ((${#new[@]} == 1)) && default=${new[0]}
    ask pick "The board: a number from the USB list, a serial (16 hex digits), or a listed name" "$default"
fi
while :; do
    if [[ $pick =~ ^[0-9]+$ && -z ${1:-} ]] && ((pick >= 1 && pick <= ${#usb[@]})); then
        serial=${usb[pick - 1]}
    elif [[ $pick =~ ^[0-9a-fA-F]{16}$ ]]; then
        serial=${pick^^}
    else
        for s in "${boards_serials[@]}"; do [[ ${board_name[$s]} == "$pick" ]] && serial=$s; done
    fi
    [[ -n $serial ]] && break
    ask pick "Not a number from the list, a 16-digit serial, nor a listed name; the board"
done

exists=''; [[ -n ${board_name[$serial]+x} ]] && exists=1
if [[ -n $exists ]]; then
    say "${board_name[$serial]} ($serial) is listed."
    if yes_no "Remove it from the file instead of changing it?"; then action=remove; else action=edit; fi
else
    say "$serial is new."
    action=add
fi
echo

keys=()
if [[ $action != remove ]]; then
    # Name.
    while :; do
        ask name "Its name (what slots, messages and --board call it)" "${board_name[$serial]:-$serial}"
        if [[ ! $name =~ ^[A-Za-z0-9._-]+$ ]]; then say "Letters, digits, . _ - only."; continue; fi
        taken=''
        for s in "${boards_serials[@]}"; do
            [[ $s != "$serial" && ${board_name[$s]} == "$name" ]] && taken=$s
        done
        [[ -z $taken ]] && break
        say "Board $taken is already called $name."
    done

    # Type.
    types=(pico2_w pimoroni_pico_plus2_w_rp2350)
    cur=${board_type[$serial]:-pico2_w}; d=1; [[ $cur == "${types[1]}" ]] && d=2
    say "Its type: 1) pico2_w (Pico 2 W, 4 MB)  2) pimoroni_pico_plus2_w_rp2350 (Pico Plus 2 W, 16 MB)"
    while :; do
        ask v "Type" "$d"
        [[ $v == 1 || $v == 2 ]] && break
    done
    type=${types[v - 1]}

    # Address, shared, development.
    others=0; for s in "${boards_serials[@]}"; do [[ $s != "$serial" ]] && others=$((others + 1)); done
    hint="blank: sos"; ((others == 0)) || hint="needed with several boards listed; blank: none"
    while :; do
        ask host "Its SSH address for the board scripts, host or user@host ($hint)" "${board_host[$serial]:-}"
        [[ -z $host || $host =~ ^[A-Za-z0-9._@:-]+$ ]] && break
        say "A host name, user@host or an IP address."
    done
    shared=no; yes_no "Shared (several people or agents use it: the slot lock applies)?" "${board_shared[$serial]:-no}" && shared=yes
    dev=no; yes_no "A development board (a public development key is expected on it)?" "${board_dev[$serial]:-no}" && dev=yes

    # Image floor.
    while :; do
        ask min "Oldest image allowed, a commit or tag (blank: no floor)" "${board_min[$serial]:-}"
        [[ -z $min ]] && break
        if [[ ! $min =~ ^[A-Za-z0-9._/-]+$ ]]; then say "A commit or a tag."; continue; fi
        git -C "${SOS_FLASH_GIT:-$root}" rev-parse -q --verify "$min^{commit}" >/dev/null 2>&1 && break
        yes_no "$min isn't a commit or tag in this repository; keep it anyway?" && break
    done
    echo

    # Keys, or open.
    say "== The images it accepts: the hashes of their signing keys (what \`bootkey\` prints)," \
        "or open, which takes any image unchecked. Add keys one answer at a time: d adds the two" \
        "public development keys (for a development board), 64 hex digits add a hash; blank: done."
    read -ra had <<<"${board_keys[$serial]:-}"
    if ((${#had[@]} > 0)); then
        for k in "${had[@]}"; do say "  $k"; done
        yes_no "Keep these ${#had[@]} key(s)?" y && keys=("${had[@]}")
    fi
    devhash() { openssl ec -in "$root/keys/dev-INSECURE-$1.pem" -pubout -outform DER 2>/dev/null | tail -c 64 | sha256sum | cut -c1-64; }
    while :; do
        ask v "Add a key (d, a hash, or blank)"
        [[ -n $v ]] || break
        if [[ $v == d ]]; then
            for n in 1 2; do
                h=$(devhash $n)
                [[ ${#h} == 64 ]] || { say "openssl couldn't hash keys/dev-INSECURE-$n.pem (keys/README.md lists it)."; continue; }
                [[ " ${keys[*]} " == *" $h "* ]] || keys+=("$h")
            done
            [[ $dev == yes ]] || say "(Note: with development = no, flashing a dev-key image here warns each time.)"
        elif [[ $v =~ ^[0-9a-fA-F]{64}$ ]]; then
            [[ " ${keys[*]} " == *" ${v,,} "* ]] || keys+=("${v,,}")
        else
            say "d, or 64 hex digits."
        fi
    done
    open=no
    if ((${#keys[@]} == 0)); then
        if [[ ${board_open[$serial]:-no} == yes ]] || yes_no "No key. Open board: any image, nothing checked?" "${board_open[$serial]:-no}"; then
            open=yes
        else
            say "A listed board with no key and not open can't be flashed (REFUSED); listing it open."
            open=yes
        fi
    fi
    echo
fi

# The section.
section=''
if [[ $action != remove ]]; then
    section=$(
        say "[$serial]"
        [[ $name == "$serial" ]] || say "name        = $name"
        [[ $type == pico2_w ]] || say "board       = $type"
        [[ -z $host ]] || say "host        = $host"
        [[ $shared == no ]] || say "shared      = yes"
        [[ $dev == no ]] || say "development = yes"
        [[ -z $min ]] || say "min-image   = $min"
        [[ $open == no ]] || say "open        = yes"
        for k in "${keys[@]}"; do say "key         = $k"; done
    )
    say "== $action, in $boards_conf:" "$section" ""
    yes_no "Write it?" y || { say "nothing written"; exit 1; }
else
    yes_no "Remove ${board_name[$serial]} ($serial) from $boards_conf?" || { say "nothing written"; exit 1; }
fi

mkdir -p "$(dirname "$boards_conf")"
tmp=$(mktemp "$(dirname "$boards_conf")/.boards.XXXXXX")
trap 'rm -f "$tmp"' EXIT
{
    if [[ -e $boards_conf ]]; then
        # Everything but this board's section, which runs from its [serial] line to the next
        # blank line, section or the end; the new section goes where the old one was, or at
        # the end. Comments between sections stay.
        awk -v s="$serial" -v sec="$section" '
            /^[[:space:]]*\[[0-9a-fA-F]{16}\][[:space:]]*(#.*)?$/ {
                t = $0; sub(/^[[:space:]]*\[/, "", t); sub(/\].*$/, "", t)
                skipping = (toupper(t) == toupper(s))
                if (skipping) { if (sec != "") print sec; placed = 1; next }
            }
            skipping && /^[[:space:]]*$/ { skipping = 0 }
            !skipping { print }
            END { if (!placed && sec != "") { if (NR > 0) print ""; print sec } }
        ' "$boards_conf"
    else
        say "# The boards this machine flashes: tools/board/boards.sh reads it (docs/development.md," \
            "# \"Boards and board slots\"). \`just setup-boards\` adds, changes or removes a board." ""
        say "$section"
    fi
} > "$tmp"
[[ -e $boards_conf ]] && chmod --reference="$boards_conf" "$tmp" 2>/dev/null || true
# Parsed before it replaces the file: a file boards.sh refuses is never put in place.
SOS_BOARDS_CONF=$tmp "$root/tools/board/boards.sh" list >/dev/null
mv -f "$tmp" "$boards_conf"
trap - EXIT
say "$boards_conf written. It now lists:"
"$root/tools/board/boards.sh" list | awk -F'\t' '{ printf "  %s  %-12s %s\n", $1, $2, $7 }'
