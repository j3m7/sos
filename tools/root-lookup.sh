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
#
# Not found, and p11-kit's `trust` is installed: a root this computer trusts for another purpose
# only (email, say) is named as that, so that it doesn't read as an unknown one (#1100). It is
# still not found, with exit status 1: such a root doesn't vouch for a TLS server.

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

# A certificate file's SHA-256 (hex digits only) and its name. fingerprint fails if it isn't one.
fingerprint() {
    local fp
    fp=$(openssl x509 -in "$1" -noout -fingerprint -sha256 2>/dev/null) || return 1
    fp=${fp#*=}
    printf '%s' "${fp//:/}"
}
name_of() {
    local name
    name=$(openssl x509 -in "$1" -noout -subject -nameopt multiline | sed -n 's/^ *commonName *= *//p')
    [[ -n $name ]] || name=$(openssl x509 -in "$1" -noout -subject -nameopt oneline)
    printf '%s' "$name"
}

# p11-kit's anchors for one purpose that match: "<fingerprint> <name>" a line. Fails if it can't say.
anchors() {
    local der fp
    trust extract --format=pem-bundle --filter=ca-anchors --purpose="$1" "$tmp/$1" >/dev/null 2>&1 || return 1
    while read -r der; do                       # one certificate's base64 a line
        fp=$(base64 -d <<<"$der" | sha256sum)
        fp=${fp%% *}
        fp=${fp^^}
        [[ $fp == "$want"* ]] || continue
        base64 -d <<<"$der" | openssl x509 -inform DER -out "$tmp/one" 2>/dev/null || continue
        printf '%s %s\n' "$fp" "$(name_of "$tmp/one")"
    done < <(awk '/^-----BEGIN/ { b = ""; in_it = 1; next } /^-----END/ { print b; in_it = 0 } in_it { b = b $0 }' "$tmp/$1")
    return 0
}

# Not found: say so if it is trusted for something else and not for servers.
other_purposes() {
    command -v trust >/dev/null || return 0
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    local purpose fp name servers
    local -A purposes=() names=()
    for purpose in email code-signing client-auth; do
        while read -r fp name; do
            purposes[$fp]+=${purposes[$fp]:+, }$purpose
            names[$fp]=$name
        done < <(anchors "$purpose")
    done
    (( ${#purposes[@]} )) || return 0
    # Trusted for servers too, only not in <dir>, or that can't be told: nothing to add.
    servers=$(anchors server-auth) || return 0
    while read -r fp name; do
        [[ -z $fp ]] || unset "purposes[$fp]"
    done <<<"$servers"
    for fp in "${!purposes[@]}"; do
        printf '%s: trusted for %s only, not server auth\n' "${names[$fp]}" "${purposes[$fp]}"
    done
    (( ! ${#purposes[@]} )) ||
        echo "If 'tls roots add' names another root for this server, look that one up instead."
}

declare -A seen=()
found=0
for f in "$dir"/*; do
    [[ -f $f ]] || continue
    fp=$(fingerprint "$f") || continue
    [[ $fp == "$want"* ]] || continue
    [[ -z ${seen[$fp]:-} ]] || continue          # the same certificate under another name
    seen[$fp]=1
    found=1
    name=$(name_of "$f")
    end=$(date -u -d "$(openssl x509 -in "$f" -noout -enddate | cut -d= -f2)" +%Y-%m-%d 2>/dev/null ||
          openssl x509 -in "$f" -noout -enddate | cut -d= -f2)
    printf '%s  (%s, expires %s)\n' "$name" "$f" "$end"
    if (( ${#want} < 64 )); then
        printf '  SHA-256 %s\n' "$(sed 's/../&:/g; s/:$//' <<<"$fp")"
    fi
done
if (( !found )); then
    echo "not in your trust store ($dir)"
    other_purposes || true                  # only a remark: the answer stays "not found"
    exit 1
fi
