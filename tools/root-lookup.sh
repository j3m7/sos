#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Look a root certificate's SHA-256 fingerprint up in this computer's trusted roots, to check
# what `tls roots add` shows on the board before typing 'yes' (docs/tls.md, docs/design/
# tls-roots-add.md §8). This computer's CA package is a source independent of the board's
# network path: a fake root served to the board won't be in it.
#
#   tools/root-lookup.sh [-d <dir>] <fingerprint>
#
# <fingerprint>: at least 16 hex digits from its start, colons and case as you like (the board
# prints the whole fingerprint next to the prompt: paste that). Fewer than 16 are refused: an
# 8-digit prefix is about 2^32 tries to forge, minutes on a PC (#489). <dir>: the certificates to search (default
# /etc/ssl/certs; every file that holds one certificate). Prints each match, or "not in your
# trust store". Exit status 0 if found, 1 if not, 2 on bad usage.

set -euo pipefail

usage() {
    echo "usage: $0 [-d <dir>] <fingerprint (at least 16 hex digits)>" >&2
    exit 2
}

dir=/etc/ssl/certs
while getopts "d:" opt; do
    case $opt in
        d) dir=$OPTARG ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
[[ $# -eq 1 ]] || usage
want=$(printf '%s' "$1" | tr -d ':' | tr '[:lower:]' '[:upper:]')
[[ $want =~ ^[0-9A-F]{16,64}$ ]] || usage
[[ -d $dir ]] || { echo "$0: $dir: no such directory" >&2; exit 2; }
command -v openssl >/dev/null || { echo "$0: needs openssl" >&2; exit 2; }

declare -A seen=()
found=0
for f in "$dir"/*; do
    [[ -f $f ]] || continue
    fp=$(openssl x509 -in "$f" -noout -fingerprint -sha256 2>/dev/null) || continue
    fp=${fp#*=}
    fp=${fp//:/}
    [[ $fp == "$want"* ]] || continue
    [[ -z ${seen[$fp]:-} ]] || continue          # the same certificate under another name
    seen[$fp]=1
    found=1
    name=$(openssl x509 -in "$f" -noout -subject -nameopt multiline | sed -n 's/^ *commonName *= *//p')
    [[ -n $name ]] || name=$(openssl x509 -in "$f" -noout -subject -nameopt oneline)
    end=$(date -u -d "$(openssl x509 -in "$f" -noout -enddate | cut -d= -f2)" +%Y-%m-%d 2>/dev/null ||
          openssl x509 -in "$f" -noout -enddate | cut -d= -f2)
    printf '%s  (%s, expires %s)\n' "$name" "$f" "$end"
    if (( ${#want} < 64 )); then
        printf '  SHA-256 %s\n' "$(sed 's/../&:/g; s/:$//' <<<"$fp")"
    fi
done
if (( !found )); then
    echo "not in your trust store ($dir)"
    exit 1
fi
