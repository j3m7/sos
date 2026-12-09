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
# <file>:   what to write (default roots.pem; an existing file is replaced).
#
# A listed root is skipped, with the reason, when the source doesn't have it, when it has
# expired, or when the board's TLS would refuse it (not a CA; a key under RSA 2048 or not on
# P-256, P-384 or P-521; a key that is neither RSA nor ECDSA is skipped too). The board's
# limits are checked: at most 32 certificates and 64 KB. tools/test/root-bundle-test.sh checks
# these rules against the firmware's own TLS code.
# Prints the roots as `tls roots approve` lists them, and the file's SHA-256: the board prints
# the same line before it asks, so one comparison covers the whole file.
#
# Exit status 0 if the file was written (skipped roots included), 1 if not (nothing usable, or
# over the board's limits), 2 on bad usage or a malformed list.

set -euo pipefail

max_certs=32                    # CERTBUNDLE_MAX_CERTS (src/tls/certbundle.h)
max_bytes=$((64 * 1024))        # CERTSTORE_FILE_MAX (src/tls/certstore.h)

usage() {
    echo "usage: $0 [-l <list>] [-s <directory or PEM bundle>] [-o <file>]" >&2
    exit 2
}

list=$(dirname "$0")/root-bundle.list
src=/etc/ssl/certs
out=roots.pem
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
[[ -f $list ]] || { echo "$0: $list: no such list" >&2; exit 2; }
[[ -e $src ]] || { echo "$0: $src: no such directory or file" >&2; exit 2; }
command -v openssl >/dev/null || { echo "$0: needs openssl" >&2; exit 2; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# The list: fingerprints in order, and each one's name.
want=()
declare -A name=()
n=0
while IFS= read -r line || [[ -n $line ]]; do
    n=$((n + 1))
    line=${line%%#*}
    read -r fp rest <<<"$line" || true
    [[ -n $fp ]] || continue
    fp=$(printf '%s' "$fp" | tr -d ':' | tr '[:lower:]' '[:upper:]')
    if [[ ! $fp =~ ^[0-9A-F]{64}$ || -z $rest ]]; then
        echo "$0: $list line $n: expected a 64-digit SHA-256 fingerprint and a name" >&2
        exit 2
    fi
    if [[ -n ${name[$fp]:-} ]]; then
        echo "$0: $list line $n: ${name[$fp]} is listed twice" >&2
        exit 2
    fi
    want+=("$fp")
    name[$fp]=$rest
done < "$list"
[[ ${#want[@]} -gt 0 ]] || { echo "$0: $list names no roots" >&2; exit 2; }

# A PEM bundle as source: one file per certificate, as in a directory.
dir=$src
if [[ ! -d $src ]]; then
    dir=$tmp/split
    mkdir "$dir"
    awk -v d="$dir" '
        /-----BEGIN CERTIFICATE-----/ { f = sprintf("%s/%05d.pem", d, ++n) }
        f { print > f }
        /-----END CERTIFICATE-----/ { if (f) close(f); f = "" }' "$src"
fi

# The source's certificates by fingerprint. A system directory names each certificate two or
# three times (links by name and by hash): each file is read once.
files=$(realpath -- "$dir"/* 2>/dev/null | sort -u) || files=$(printf '%s\n' "$dir"/*)
declare -A have=()
while IFS= read -r f; do
    [[ -f $f ]] || continue
    fp=$(openssl x509 -in "$f" -noout -fingerprint -sha256 2>/dev/null) || continue
    fp=${fp#*=}
    fp=${fp//:/}
    [[ -n ${have[$fp]:-} ]] || have[$fp]=$f
done <<<"$files"
if [[ ${#have[@]} -eq 0 ]]; then
    echo "$0: $src holds no certificates" >&2
    exit 1
fi

colons() { sed 's/../&:/g; s/:$//' <<<"$1"; }

# Look at the certificate in $1: sets `why` to the reason the board's TLS wouldn't use it
# (docs/tls.md, "What TLS checks"), or to nothing, and for the listing `key` (as "RSA 4096")
# and `end` (its last day, UTC).
inspect() {
    local text alg bits curve after
    text=$(openssl x509 -in "$1" -noout -text)
    after=$(openssl x509 -in "$1" -noout -enddate | cut -d= -f2)
    end=$(date -u -d "$after" +%Y-%m-%d 2>/dev/null || echo "$after")
    alg=$(sed -n 's/^ *Public Key Algorithm: *//p' <<<"$text" | sed -n 1p)
    bits=$(sed -n 's/^.*Public-Key: (\([0-9][0-9]*\) bit.*$/\1/p' <<<"$text" | sed -n 1p)
    curve=$(sed -n 's/^ *ASN1 OID: *//p' <<<"$text" | sed -n 1p)
    case $alg in
        rsaEncryption) key="RSA $bits" ;;
        id-ecPublicKey) key="ECDSA $bits" ;;
        *) key=$alg ;;
    esac
    why=
    if ! openssl x509 -in "$1" -noout -checkend 0 >/dev/null; then
        why="it expired on $end"
    elif [[ $(grep -A1 'X509v3 Basic Constraints' <<<"$text") != *CA:TRUE* ]]; then
        why="it isn't a CA certificate"
    elif [[ $alg == rsaEncryption ]]; then
        [[ ${bits:-0} -ge 2048 ]] || why="its key is $key: the board takes RSA 2048 or more"
    elif [[ $alg == id-ecPublicKey ]]; then
        [[ $curve =~ ^(prime256v1|secp384r1|secp521r1)$ ]] ||
            why="its key is on ${curve:-an unnamed curve}: the board takes P-256, P-384 and P-521"
    else
        why="its key is $key: this tool passes RSA and ECDSA roots only"
    fi
}

# The roots to write, in the list's order.
count=0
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
    count=$((count + 1))
    cn=$(openssl x509 -in "$f" -noout -subject -nameopt multiline | sed -n 's/^ *commonName *= *//p' | sed -n 1p)
    printf '# %s\n' "${name[$fp]}" >> "$tmp/roots.pem"
    openssl x509 -in "$f" -outform PEM >> "$tmp/roots.pem"          # the certificate alone
    printf '%2d. %s: %s, CA, valid until %s\n    SHA-256 %s\n' "$count" "${cn:-(no common name)}" \
        "$key" "$end" "$(colons "$fp")" >> "$tmp/listing"
done

if (( skipped )); then
    echo "$skipped of ${#want[@]} listed root(s) skipped. One that $src doesn't have isn't" \
         "trusted by this computer (any more): update the list, or the computer's CA package." >&2
fi
if (( count == 0 )); then
    echo "$0: none of the listed roots can be used: $out not written" >&2
    exit 1
fi
if (( count > max_certs )); then
    echo "$0: $count roots, and the board takes at most $max_certs: $out not written" >&2
    exit 1
fi
bytes=$(wc -c < "$tmp/roots.pem")
bytes=$((bytes))
if (( bytes > max_bytes )); then
    echo "$0: $bytes bytes, and the board takes at most $max_bytes (64 KB): $out not written" >&2
    exit 1
fi

hash=$(openssl dgst -sha256 -r "$tmp/roots.pem")
hash=$(printf '%s' "${hash%% *}" | tr '[:lower:]' '[:upper:]')
cp "$tmp/roots.pem" "$out"

echo "$out: $count certificate(s), $bytes bytes (the board takes up to $max_certs and 64 KB):"
cat "$tmp/listing"
echo "File SHA-256: $(colons "$hash")"
cat <<EOF

To use it on a board:
  1. SFTP:    put $(basename "$out") incoming/roots.pem     ('mkdir incoming' first on a new card)
  2. console: mv /incoming/roots.pem /var/conf/tls/roots.pem
     A board that has the file refuses the mv: 'rm /var/conf/tls/roots.pem' first. Roots
     added there with 'tls roots add' go with it.
  3. console: tls roots approve
     Type 'yes' only if the "File SHA-256" it prints is the one above.
EOF
