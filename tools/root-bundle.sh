#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Make a roots.pem for a board's /var/conf/tls/roots.pem out of this computer's trusted roots
# (docs/tls.md, "A starter bundle"): the roots named in a list, each copied from the computer's
# CA package, in a file small enough for the board. Nothing is downloaded and nothing is built
# into the firmware: the list says which roots, the CA package supplies them, and a root that
# package no longer trusts is left out.
#
#   tools/root-bundle.sh [-l <list>] [-s <source>] [-o <file>]
#
# <list>:   which roots, by SHA-256 fingerprint (default: root-bundle.list beside this script,
#           the roots of the largest public CAs; its head describes the format).
# <source>: where the certificates come from: a directory of files that hold one certificate
#           each (default /etc/ssl/certs), or one PEM bundle (curl's cacert.pem, say).
# <file>:   what to write (default roots.pem; an existing file is replaced, whole or not at all).
#
# A listed root is skipped, with the reason, when the source doesn't have it, when it has
# expired or isn't valid yet (by this computer's clock), or when the board's TLS would refuse
# it: not a CA, a key usage without certificate signing, an RSA key under 2048 bits, an ECDSA
# key not on P-256, P-384 or P-521. Two kinds are skipped though a board would load them: an
# RSA key over 4096 bits (the firmware's big-number math is built for 4096: SP_INT_BITS in
# config/user_settings.h) and a key that is neither RSA nor ECDSA. The board's limits are
# checked: at most 32 certificates and 64 KB. tools/test/root-bundle-test.sh checks these
# rules against the firmware's own TLS code.
#
# Before the file is written it is read back: each certificate in it must be the listed one,
# by fingerprint. Prints the roots much as `tls roots approve` lists them (with the key's size;
# the last day in UTC, where the board uses its time zone), and the file's SHA-256: the board
# prints the same line before it asks, so one comparison covers the whole file.
#
# Exit status 0 if the file was written (skipped roots included: they are named on standard
# error), 1 if not (nothing usable, over the board's limits, or a step failed), 2 on bad usage
# or a malformed list.
#
# Needs bash 4 or later and the openssl command (run with OpenSSL 4.1 on Linux; a root's "not
# valid yet" is only seen where openssl x509 has -dateopt, OpenSSL 3.0 or later).

set -euo pipefail

max_certs=32                    # CERTBUNDLE_MAX_CERTS (src/tls/certbundle.h)
max_bytes=$((64 * 1024))        # CERTSTORE_FILE_MAX (src/tls/certstore.h)

# Every way out goes through bail(), usage() or the last line: anything else is a step that
# failed (openssl on a damaged file, a full disk), which the EXIT trap reports as status 1.
tmp=
part=
out=roots.pem
meant=
written=
on_exit() {
    local status=$?
    [[ -z $tmp ]] || rm -rf "$tmp"
    [[ -z $part ]] || rm -f "$part"
    if [[ -z $meant ]]; then
        if [[ -n $written ]]; then
            echo "$0: stopped by an error (status $status) after writing $out" >&2
        else
            echo "$0: stopped by an error (status $status): $out not written" >&2
        fi
        exit 1
    fi
}
trap on_exit EXIT

bail() {
    local status=$1
    shift
    echo "$0: $*" >&2
    meant=1
    exit "$status"
}

usage() {
    echo "usage: $0 [-l <list>] [-s <directory or PEM bundle>] [-o <file>]" >&2
    meant=1
    exit 2
}

if (( BASH_VERSINFO[0] < 4 )); then
    bail 2 "needs bash 4 or later (this is $BASH_VERSION)"
fi

list=$(dirname "$0")/root-bundle.list
src=/etc/ssl/certs
while getopts "l:s:o:" opt; do
    case $opt in
        l) list=$OPTARG ;;
        s) src=$OPTARG ;;
        o) out=$OPTARG ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
[[ $# -eq 0 ]] || usage
[[ -f $list ]] || bail 2 "$list: no such list"
[[ -e $src ]] || bail 2 "$src: no such directory or file"
[[ ! -d $out ]] || bail 2 "$out is a directory: name the file to write"
command -v openssl >/dev/null || bail 2 "needs openssl"

tmp=$(mktemp -d)

# The list: fingerprints in order, and each one's name.
want=()
declare -A name=()
n=0
while IFS= read -r line || [[ -n $line ]]; do
    n=$((n + 1))
    line=${line%$'\r'}
    line=${line%%#*}
    read -r fp rest <<<"$line" || true
    [[ -n $fp ]] || continue
    fp=$(printf '%s' "$fp" | tr -d ':' | tr '[:lower:]' '[:upper:]')
    if [[ ! $fp =~ ^[0-9A-F]{64}$ || -z $rest ]]; then
        bail 2 "$list line $n: expected a 64-digit SHA-256 fingerprint and a name"
    fi
    # The name becomes a comment in the file, where a "-----BEGIN" would read as a PEM block.
    if [[ $rest == *-----* ]]; then
        bail 2 "$list line $n: a name can't hold '-----'"
    fi
    if [[ -n ${name[$fp]:-} ]]; then
        bail 2 "$list line $n: ${name[$fp]} is listed twice"
    fi
    want+=("$fp")
    name[$fp]=$rest
done < "$list"
[[ ${#want[@]} -gt 0 ]] || bail 2 "$list names no roots"

# split_pem <file> <directory>: one numbered file per certificate block (00001.pem, ...).
split_pem() {
    mkdir "$2"
    awk -v d="$2" '
        /-----BEGIN CERTIFICATE-----/ { f = sprintf("%s/%05d.pem", d, ++n) }
        f { print > f }
        /-----END CERTIFICATE-----/ { if (f) close(f); f = "" }' "$1"
}

# fingerprint <file>: its (first) certificate's SHA-256 as 64 hex digits, or nothing.
fingerprint() {
    local f
    f=$(openssl x509 -in "$1" -noout -fingerprint -sha256 2>/dev/null) || return 0
    f=${f#*=}
    printf '%s' "${f//:/}"
}

# A PEM bundle as source: one file per certificate, as in a directory.
dir=$src
if [[ ! -d $src ]]; then
    dir=$tmp/split
    split_pem "$src" "$dir"
fi

# The source's certificates by fingerprint. A system directory names each certificate two or
# three times (links by name and by hash): each file is read once.
files=$(realpath -- "$dir"/* 2>/dev/null | sort -u) || files=$(printf '%s\n' "$dir"/*)
declare -A have=()
while IFS= read -r f; do
    [[ -f $f ]] || continue
    fp=$(fingerprint "$f")
    [[ -n $fp ]] || continue
    [[ -n ${have[$fp]:-} ]] || have[$fp]=$f
done <<<"$files"
if [[ ${#have[@]} -eq 0 ]]; then
    bail 1 "$src holds no certificates"
fi

colons() { sed 's/../&:/g; s/:$//' <<<"$1"; }

# Look at the certificate in $1: sets `why` to the reason it is skipped (the head of this
# file; docs/tls.md, "What TLS checks"), or to nothing, and for the listing `key` (as
# "RSA 4096") and `end` (its last day, UTC).
inspect() {
    local text alg bits curve after start ku
    text=$(openssl x509 -in "$1" -noout -text)
    after=$(openssl x509 -in "$1" -noout -enddate | cut -d= -f2)
    end=$(date -u -d "$after" +%Y-%m-%d 2>/dev/null || echo "$after")
    # "2031-05-01 00:00:00Z", which compares as text; nothing from an openssl without -dateopt.
    start=$(openssl x509 -in "$1" -noout -startdate -dateopt iso_8601 2>/dev/null | cut -d= -f2) ||
        start=
    alg=$(sed -n 's/^ *Public Key Algorithm: *//p' <<<"$text" | sed -n 1p)
    bits=$(sed -n 's/^.*Public-Key: (\([0-9][0-9]*\) bit.*$/\1/p' <<<"$text" | sed -n 1p)
    curve=$(sed -n 's/^ *ASN1 OID: *//p' <<<"$text" | sed -n 1p)
    ku=$(awk '/X509v3 Key Usage/ { getline; print; exit }' <<<"$text")
    case $alg in
        rsaEncryption) key="RSA $bits" ;;
        id-ecPublicKey) key="ECDSA $bits" ;;
        *) key=$alg ;;
    esac
    why=
    if ! openssl x509 -in "$1" -noout -checkend 0 >/dev/null; then
        why="it expired on $end"
    elif [[ $start =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}\ [0-9:]{8}Z$ &&
            $start > $(date -u +'%Y-%m-%d %H:%M:%SZ') ]]; then
        why="it isn't valid before ${start%% *}"
    elif [[ $(grep -A1 'X509v3 Basic Constraints' <<<"$text") != *CA:TRUE* ]]; then
        why="it isn't a CA certificate"
    elif [[ $text == *"X509v3 Key Usage"* && $ku != *"Certificate Sign"* ]]; then
        why="its key usage doesn't allow signing certificates"
    elif [[ $alg == rsaEncryption ]]; then
        (( ${bits:-0} >= 2048 && ${bits:-0} <= 4096 )) ||
            why="its key is $key: the board takes RSA 2048 to 4096"
    elif [[ $alg == id-ecPublicKey ]]; then
        [[ $curve =~ ^(prime256v1|secp384r1|secp521r1)$ ]] ||
            why="its key is on ${curve:-an unnamed curve}: the board takes P-256, P-384 and P-521"
    else
        why="its key is $key: this tool passes RSA and ECDSA roots only"
    fi
}

# The roots to write, in the list's order.
wrote=()
skipped=0
: > "$tmp/roots.pem"
: > "$tmp/listing"
for fp in "${want[@]}"; do
    f=${have[$fp]:-}
    if [[ -z $f ]]; then
        echo "skipped: ${name[$fp]}: not in $src" >&2
        skipped=$((skipped + 1))
        continue
    fi
    inspect "$f"
    if [[ -n $why ]]; then
        echo "skipped: ${name[$fp]}: $why" >&2
        skipped=$((skipped + 1))
        continue
    fi
    wrote+=("$fp")
    cn=$(openssl x509 -in "$f" -noout -subject -nameopt multiline | sed -n 's/^ *commonName *= *//p' | sed -n 1p)
    printf '# %s\n' "${name[$fp]}" >> "$tmp/roots.pem"
    openssl x509 -in "$f" -outform PEM >> "$tmp/roots.pem"          # the certificate alone
    printf '%2d. %s: %s, CA, valid until %s\n    SHA-256 %s\n' "${#wrote[@]}" \
        "${cn:-(no common name)}" "$key" "$end" "$(colons "$fp")" >> "$tmp/listing"
done
count=${#wrote[@]}

if (( skipped )); then
    echo "$skipped of ${#want[@]} listed root(s) skipped. One that $src doesn't have isn't" \
         "trusted by this computer (any more): update the list, or the computer's CA package." >&2
fi
if (( count == 0 )); then
    bail 1 "none of the listed roots can be used: $out not written"
fi
if (( count > max_certs )); then
    bail 1 "$count roots, and the board takes at most $max_certs: $out not written"
fi
bytes=$(wc -c < "$tmp/roots.pem")
bytes=$((bytes))
if (( bytes > max_bytes )); then
    bail 1 "$bytes bytes, and the board takes at most $max_bytes (64 KB): $out not written"
fi

# Read the file back: as many certificates as were taken, each the listed one, in order.
split_pem "$tmp/roots.pem" "$tmp/back"
blocks=$(grep -c -- '-----BEGIN ' "$tmp/roots.pem") || true
[[ $blocks -eq $count ]] ||
    bail 1 "the file holds $blocks PEM block(s), not the $count roots taken: $out not written"
i=0
for fp in "${wrote[@]}"; do
    i=$((i + 1))
    [[ $(fingerprint "$(printf '%s/%05d.pem' "$tmp/back" "$i")") == "$fp" ]] ||
        bail 1 "certificate $i read back from the file isn't ${name[$fp]}: $out not written"
done

hash=$(openssl dgst -sha256 -r "$tmp/roots.pem")
hash=$(printf '%s' "${hash%% *}" | tr '[:lower:]' '[:upper:]')

# Whole or not at all: beside the destination first, then renamed over it.
part=$out.$$.part
if ! cp "$tmp/roots.pem" "$part" || ! mv -f "$part" "$out"; then
    bail 1 "can't write $out"
fi
part=
written=1

echo "$out: $count certificate(s), $bytes bytes (the board takes up to $max_certs and 64 KB):"
cat "$tmp/listing"
echo "File SHA-256: $(colons "$hash")"
cat <<EOF

To use it on a board:
  1. SFTP:    put $(basename "$out") incoming/roots.pem     ('mkdir incoming' first on a new card)
  2. console: mv /incoming/roots.pem /var/conf/tls/roots.pem
     A board that has the file refuses the mv: 'rm /var/conf/tls/roots.pem' first. Roots
     added there with 'tls roots add' go with it. A card without /var/conf/tls: 'mkdir' it
     first (docs/tls.md, "A bundle made elsewhere").
  3. console: tls roots approve
     Type 'yes' only if the "File SHA-256" it prints is the one above.
EOF
meant=1
