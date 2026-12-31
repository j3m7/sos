# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
# shellcheck shell=bash
#
# SOS's commands for compare-standin.sh, as functions of bash. A program of the kit is run by program.py.
if [[ $- == *i* ]]; then       # from the background it would be stopped
    bind 'set enable-bracketed-paste off'
    stty -echoctl
fi
command_not_found_handle() {
    case $1 in
    */*) ;;
    *) echo "$1: unknown command" >&2; return 127 ;;
    esac
}
version() { echo "SOS v0-standin (000000000000)"; }
uptime() { read -r s _ < /proc/uptime; s=${s%.*}; printf 'up %dd %02d:%02d:%02d (last reset: power)\n' $((s / 86400)) $((s / 3600 % 24)) $((s / 60 % 60)) $((s % 60)); }
mem() { echo "heap:  60000 in use, 70000 top, 340000 total"; echo "psram: $((100000 + SECONDS)) in use, 8000000 total"; echo "  ext4        5644   $((90000 + SECONDS)), 393004 peak"; }
core1() { echo "core 1 was reset 0 times; 0 tasks began without"; }
dmesg() { echo "nothing"; }
id() { echo "uid=1001($USER) gid=1001($USER) groups=1001($USER)"; }
ps() { python3 "$HERE/program.py" ps; }
kill() { case $1 in %*) builtin kill "$1" ;; *) for n; do builtin kill "$(cut -f1 "$STANDIN/ps/$n")"; done ;; esac; }
secret() {
    case $1 in
    add) [ -z "${NO_QUESTION:-}" ] || { echo "secret: no"; return 1; }; read -r -s -p "Secret '$2': " _; echo; echo "$2 $3" > "$STANDIN/secret" ;;
    remove) command rm "$STANDIN/secret" ;;
    *) cat "$STANDIN/secret" 2> /dev/null || echo "no secrets" ;;
    esac
}
cc() { python3 "$HERE/program.py" cc "$@"; }
make() { command make -r SHELL="$HERE/recipe.sh" "$@" | sed 's/ # link (both)$//'; return "${PIPESTATUS[0]}"; }
native() { [ "$1" != -m ] || shift 2; "$@"; }
timed() { "$@"; local r=$?; echo "time: 1.000 s"; echo "cpu:  0.1 s, core 1 0.500 s"; return $r; }    # `time`: ssh.py
sh() { [ -x "$1" ] || { echo "sh: $1: not marked to run: chmod +x; nothing ran" >&2; return 0; }; bash "$@"; }
sha256sum() {               # of the program itself, not of what stands for it (ssh.py, program())
    local f real
    for f; do
        real=$(sed -n 's/^# real //p' "$f" 2> /dev/null)
        command sha256sum "${real:-$f}" | sed "s|  .*|  $f|"
    done
    [ $# -gt 0 ] || command sha256sum
}
ls() {                      # SOS has a message of its own for a missing directory on the way
    if [ $# = 1 ] && [ ! -e "$1" ] && [ "$1" != -a ]; then
        if [ -d "$(dirname "$1")" ]; then echo "ls: $1: no such file" >&2; else echo "ls: $1: no such directory" >&2; fi
        return 1
    fi
    command ls "$@"
}
rm() {                      # an empty directory goes by plain rm on SOS
    if [ $# = 1 ] && [ -d "$1" ]; then rmdir "$1"; else command rm "$@"; fi
}
