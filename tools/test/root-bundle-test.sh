#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/root-bundle.sh: which listed roots reach the file, which are skipped and why,
# the board's limits, the hash it prints, and that the list in the repository reads. The trust
# store is a scratch directory of certificates made here with openssl.
#
# With <checker> (tests/root_bundle_check.c, built by the host tests: it loads a roots.pem with
# the firmware's own parser, root check and wolfSSL build), also that the tool and a board
# agree on the certificates made here: every kind the tool writes a board uses, and every kind
# it skips because a board would refuse it, a board does refuse. Then, if this computer has a
# CA directory, the repository's list is run against it and
# what the tool writes must load: the roots a board will really get (#1145: two of them, with
# serial number 0, were refused by boards). The list names roots by fingerprint, so the
# computer's CA package decides only which of them are found, never what they hold.
# Exits with the number of failed checks.
#
# Usage: tools/test/root-bundle-test.sh [<checker>]

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tool=$root/tools/root-bundle.sh
checker=${1:-}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

fail() {
    echo "FAIL: $1"
    [[ -z ${2:-} ]] || echo "$2" | sed 's/^/    /'
    failed=$((failed + 1))
}

# cert <file> <common name> <openssl req arguments...>: a self-signed certificate in the store.
store=$tmp/store
mkdir "$store"
cert() {
    local file=$1 cn=$2
    shift 2
    openssl req -x509 -nodes -keyout "$tmp/key.pem" -out "$store/$file" -subj "/CN=$cn" "$@" \
        >/dev/null 2>&1
}
fp() { openssl x509 -in "$store/$1" -noout -fingerprint -sha256 | cut -d= -f2 | tr -d ':'; }
ec=(-newkey ec -pkeyopt ec_paramgen_curve:P-256 -days 3650)

cert a.pem "Test Root A" "${ec[@]}" -addext "basicConstraints=critical,CA:TRUE"
cert b.pem "Test Root B" -newkey rsa:2048 -days 3650 -addext "basicConstraints=critical,CA:TRUE"
cert c.pem "Test Root C" -newkey ec -pkeyopt ec_paramgen_curve:P-384 -days 3650 \
    -addext "basicConstraints=critical,CA:TRUE"
cert leaf.pem "leaf.example" "${ec[@]}" -addext "basicConstraints=critical,CA:FALSE"
cert weak.pem "Weak Root" -newkey rsa:1024 -days 3650 -addext "basicConstraints=critical,CA:TRUE"
cert curve.pem "Other Curve Root" -newkey ec -pkeyopt ec_paramgen_curve:secp256k1 -days 3650 \
    -addext "basicConstraints=critical,CA:TRUE"
cert p224.pem "Small Curve Root" -newkey ec -pkeyopt ec_paramgen_curve:secp224r1 -days 3650 \
    -addext "basicConstraints=critical,CA:TRUE"
cert nosign.pem "No Signing Root" "${ec[@]}" -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,digitalSignature"
# -not_after needs OpenSSL 3.4: without it the expired case is left out, and said so.
cert old.pem "Expired Root" -newkey ec -pkeyopt ec_paramgen_curve:P-256 \
    -not_before 20200101000000Z -not_after 20210101000000Z \
    -addext "basicConstraints=critical,CA:TRUE" || rm -f "$store/old.pem"
cert future.pem "Future Root" -newkey ec -pkeyopt ec_paramgen_curve:P-256 \
    -not_before 20900101000000Z -not_after 20990101000000Z \
    -addext "basicConstraints=critical,CA:TRUE" || rm -f "$store/future.pem"
for f in a b c leaf weak curve p224 nosign; do
    [[ -s $store/$f.pem ]] || { echo "root-bundle test: openssl couldn't make $f.pem"; exit 1; }
done
ln -s a.pem "$store/0a1b2c3d.0"              # as a system directory names it a second time
echo "not a certificate" > "$store/README"

# run <list file> [options...]: the tool on the scratch store, into $tmp/out.pem; sets status,
# out (its standard output) and err.
run() {
    local list=$1
    shift
    status=0
    out=$("$tool" -l "$list" -s "$store" -o "$tmp/out.pem" "$@" 2>"$tmp/err") || status=$?
    err=$(cat "$tmp/err")
}

# 1. Three good roots: all in the file, in the list's order, each under its name; the hash
# printed is the file's, in the board's form.
cat > "$tmp/good.list" <<EOF
# a comment, then a blank line

$(fp c.pem)  Root C   # the list's name, not the certificate's
$(fp a.pem | sed 's/../&:/g; s/:$//' | tr '[:upper:]' '[:lower:]')  Root A
$(fp b.pem)  Root B
EOF
rm -f "$tmp/out.pem"
run "$tmp/good.list"
want=$(printf '# Root C\n# Root A\n# Root B\n')
got=$(grep '^#' "$tmp/out.pem" 2>/dev/null)
hash=$(openssl dgst -sha256 -r "$tmp/out.pem" 2>/dev/null | cut -c1-64 | tr '[:lower:]' '[:upper:]' |
       sed 's/../&:/g; s/:$//')
if [[ $status -ne 0 || $got != "$want" || $(grep -c 'BEGIN CERTIFICATE' "$tmp/out.pem") -ne 3 ]]; then
    fail "three good roots: status $status, comments '$got'" "$out$err"
elif ! grep -qx "File SHA-256: $hash" <<<"$out"; then
    fail "three good roots: the hash printed isn't the file's ($hash)" "$out"
elif ! grep -q '^ 1\. Test Root C: ECDSA 384, CA, valid until 20' <<<"$out" ||
     ! grep -q '^ 3\. Test Root B: RSA 2048, CA, valid until 20' <<<"$out"; then
    fail "three good roots: the listing" "$out"
elif [[ -n $err ]]; then
    fail "three good roots: nothing was skipped, but it wrote to standard error" "$err"
fi
# The certificates in the file are the listed ones, in the list's order.
mkdir "$tmp/back"
awk -v d="$tmp/back" '/-----BEGIN CERTIFICATE-----/ { f = d "/" ++n ".pem" } f { print > f }
                      /-----END CERTIFICATE-----/ { close(f); f = "" }' "$tmp/out.pem"
got=
for i in 1 2 3; do
    got+=$(openssl x509 -in "$tmp/back/$i.pem" -noout -fingerprint -sha256 2>/dev/null |
           cut -d= -f2 | tr -d ':')" "
done
[[ $got == "$(fp c.pem) $(fp a.pem) $(fp b.pem) " ]] ||
    fail "three good roots: the certificates in the file aren't the listed ones, in order" "$got"

# 1b. A list with CRLF line ends reads the same, and no CR reaches the file.
sed 's/$/\r/' "$tmp/good.list" > "$tmp/crlf.list"
status=0
out=$("$tool" -l "$tmp/crlf.list" -s "$store" -o "$tmp/out1b.pem" 2>&1) || status=$?
if [[ $status -ne 0 ]] || ! cmp -s "$tmp/out.pem" "$tmp/out1b.pem"; then
    fail "a list with CRLF line ends: status $status, or a different file" "$out"
fi

# 2. The same roots from one PEM bundle: the same file, byte for byte.
cat "$store"/a.pem "$store"/b.pem "$store"/c.pem "$store"/leaf.pem > "$tmp/bundle.pem"
status=0
out=$("$tool" -l "$tmp/good.list" -s "$tmp/bundle.pem" -o "$tmp/out2.pem" 2>&1) || status=$?
if [[ $status -ne 0 ]] || ! cmp -s "$tmp/out.pem" "$tmp/out2.pem"; then
    fail "a PEM bundle as the source: status $status, or a different file" "$out"
fi

# 3. Roots the board wouldn't take, and one the store doesn't have: each skipped with its
# reason, the good one still written.
{
    echo "$(fp a.pem)  Root A"
    echo "$(fp leaf.pem)  A server"
    echo "$(fp weak.pem)  Weak"
    echo "$(fp curve.pem)  Curve"
    echo "$(fp p224.pem)  Small"
    echo "$(fp nosign.pem)  No signing"
    [[ -e $store/future.pem ]] && echo "$(fp future.pem)  Future"
    echo "00112233445566778899AABBCCDDEEFF00112233445566778899AABBCCDDEEFF  Gone"
    [[ -e $store/old.pem ]] && echo "$(fp old.pem)  Old"
} > "$tmp/mixed.list"
run "$tmp/mixed.list"
reasons=("skipped: A server: it isn't a CA certificate"
         "skipped: Weak: its key is RSA 1024: the board takes RSA 2048 to 4096"
         "skipped: No signing: its key usage doesn't allow signing certificates"
         "skipped: Curve: its key is on secp256k1: the board takes P-256, P-384 and P-521"
         "skipped: Small: its key is on secp224r1: the board takes P-256, P-384 and P-521"
         "skipped: Gone: not in $store")
if [[ -e $store/old.pem ]]; then
    reasons+=("skipped: Old: it expired on 2021-01-01")
else
    echo "root-bundle test: this openssl has no -not_after: the expired root isn't tested"
fi
if [[ -e $store/future.pem ]]; then
    reasons+=("skipped: Future: it isn't valid before 2090-01-01")
else
    echo "root-bundle test: this openssl has no -not_before: the root not valid yet isn't tested"
fi
if [[ $status -ne 0 || $(grep -c 'BEGIN CERTIFICATE' "$tmp/out.pem") -ne 1 ]]; then
    fail "a list with unusable roots: status $status, or not 1 certificate written" "$out$err"
fi
for r in "${reasons[@]}"; do
    grep -qxF "$r" <<<"$err" || fail "a list with unusable roots: no line '$r'" "$err"
done
grep -q "^${#reasons[@]} of $(grep -c . "$tmp/mixed.list") listed root(s) skipped" <<<"$err" ||
    fail "a list with unusable roots: the count of skipped roots" "$err"

# 4. Nothing usable: status 1, and the file from before is left as it was.
before=$(openssl dgst -sha256 -r "$tmp/out.pem")
echo "$(fp leaf.pem)  A server" > "$tmp/none.list"
run "$tmp/none.list"
if [[ $status -ne 1 || $(openssl dgst -sha256 -r "$tmp/out.pem") != "$before" ]] ||
   ! grep -q 'not written' <<<"$err"; then
    fail "nothing usable: status $status (wanted 1), or the output file changed" "$out$err"
fi

# 5. More roots than the board takes: status 1, nothing written. 32 is fine. (A store of their
# own: the other cases needn't read 33 more certificates on every run.)
main_store=$store
store=$tmp/many
mkdir "$store"
: > "$tmp/many.list"
for i in $(seq 1 33); do
    cert "m$i.pem" "Many $i" "${ec[@]}"
    echo "$(fp "m$i.pem")  Many $i" >> "$tmp/many.list"
done
rm -f "$tmp/out.pem"
run "$tmp/many.list"
if [[ $status -ne 1 || -e $tmp/out.pem ]] || ! grep -q '33 roots, and the board takes at most 32' <<<"$err"; then
    fail "33 roots: status $status (wanted 1), or a file was written" "$out$err"
fi
head -n 32 "$tmp/many.list" > "$tmp/full.list"
run "$tmp/full.list"
if [[ $status -ne 0 || $(grep -c 'BEGIN CERTIFICATE' "$tmp/out.pem" 2>/dev/null) -ne 32 ]]; then
    fail "32 roots: status $status (wanted 0), or not 32 certificates" "$out$err"
fi
store=$main_store

# 5b. More bytes than the board takes: status 1, nothing written. (One root under a name of
# 66,000 characters: the name is the comment above it in the file.)
echo "$(fp a.pem)  $(printf 'x%.0s' $(seq 1 66000))" > "$tmp/big.list"
rm -f "$tmp/out.pem"
run "$tmp/big.list"
if [[ $status -ne 1 || -e $tmp/out.pem ]] ||
   ! grep -q 'bytes, and the board takes at most 65536 (64 KB)' <<<"$err"; then
    fail "over 64 KB: status $status (wanted 1), or a file was written" "${err:0:300}"
fi

# 6. Malformed lists: status 2 with the line's number.
bad_list() {
    local what=$1 want_text=$2
    run "$tmp/bad.list"
    if [[ $status -ne 2 ]] || ! grep -q "$want_text" <<<"$err"; then
        fail "$what: status $status (wanted 2), or no '$want_text'" "$err"
    fi
}
printf '%s  Root A\nABCDEF  Short\n' "$(fp a.pem)" > "$tmp/bad.list"
bad_list "a short fingerprint" "line 2: expected a 64-digit"
fp a.pem > "$tmp/bad.list"
bad_list "a fingerprint without a name" "line 1: expected a 64-digit"
printf '%s  Root A\n%s  Again\n' "$(fp a.pem)" "$(fp a.pem)" > "$tmp/bad.list"
bad_list "a root listed twice" "line 2: Root A is listed twice"
echo "# nothing" > "$tmp/bad.list"
bad_list "an empty list" "names no roots"
echo "$(fp a.pem)  -----BEGIN PRIVATE KEY-----" > "$tmp/bad.list"
bad_list "a name that would read as a PEM block" "line 1: a name can't hold '-----'"

# 7. The repository's list reads, fits the board with room to spare, and leaves out the two
# roots every board has built in (ISRG Root X1, SSL.com Root Certification Authority ECC:
# src/tls/tls_roots.c). Against the scratch store none of its roots is found: status 1, not 2.
listed_fps=$(sed 's/#.*//' "$root/tools/root-bundle.list" | awk 'NF { print $1 }' | tr -d ':' |
             tr '[:lower:]' '[:upper:]')         # as the tool reads them: colons and case
status=0
err=$("$tool" -s "$store" -o "$tmp/out3.pem" 2>&1 >/dev/null) || status=$?
listed=$(grep -c '^skipped: ' <<<"$err")
if [[ $status -ne 1 || -e $tmp/out3.pem ]]; then
    fail "tools/root-bundle.list: status $status (wanted 1: read, nothing found)" "$err"
elif (( listed < 10 || listed > 28 || listed != $(grep -c . <<<"$listed_fps") )); then
    fail "tools/root-bundle.list: $listed roots (wanted 10 to 28, to leave 'tls roots add' room)"
fi
for builtin in 96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6 \
               3417BB06CC6007DA1B961C920B8AB4CE3FAD820E4AA30B9ACBC4A74EBDCEBC65; do
    ! grep -qx "$builtin" <<<"$listed_fps" ||
        fail "tools/root-bundle.list: lists a built-in root ($builtin)"
done
# Nor Certum's roots: the board smoke test's untrusted site (tools/board/smoke.d/lua.py, "http
# untrusted": www.certum.pl) must stay untrusted on a board that carries this bundle.
for certum in 5C58468D55F58E497E743982D2B50010B6D165374ACF83A7D4A32DB768C4408E \
              FE7696573855773E37A95E7AD4D9CC96C30157C15D31765BA9B15704E1AE78FD \
              B676F2EDDAE8775CD36CB0F63CD1D4603961F49E6265BA013A2F0307B6D0B804 \
              6B328085625318AA50D173C98D8BDA09D57E27413D114CF787A0F5D06C030CF6; do
    ! grep -qx "$certum" <<<"$listed_fps" ||
        fail "tools/root-bundle.list: lists a Certum root ($certum): the smoke test's untrusted site"
done
grep -q 'https://www\.certum\.pl/' "$root/tools/board/smoke.d/lua.py" ||
    fail "tools/board/smoke.d/lua.py no longer uses www.certum.pl: update the roots kept out here"

# 8. Bad usage.
status=0
"$tool" -l "$tmp/no-such.list" -s "$store" -o "$tmp/out4.pem" >/dev/null 2>&1 || status=$?
[[ $status -eq 2 ]] || fail "a missing list: status $status (wanted 2)"
status=0
"$tool" -l "$tmp/good.list" -s "$tmp/no-such-dir" -o "$tmp/out4.pem" >/dev/null 2>&1 || status=$?
[[ $status -eq 2 ]] || fail "a missing source: status $status (wanted 2)"
status=0
"$tool" -l "$tmp/good.list" -s "$store" extra >/dev/null 2>&1 || status=$?
[[ $status -eq 2 ]] || fail "an extra argument: status $status (wanted 2)"
status=0
"$tool" -l "$tmp/good.list" -s "$store" -o "$tmp" >/dev/null 2>&1 || status=$?
[[ $status -eq 2 && ! -e $tmp/roots.pem ]] || fail "a directory as the output: status $status (wanted 2)"
# A step that fails (the output's directory is gone): status 1, said, no partial file left.
status=0
err=$("$tool" -l "$tmp/good.list" -s "$store" -o "$tmp/no-such-dir/out.pem" 2>&1 >/dev/null) || status=$?
if [[ $status -ne 1 ]] || ! grep -q "can't write" <<<"$err" || compgen -G "$tmp/no-such-dir*" >/dev/null; then
    fail "an output that can't be written: status $status (wanted 1)" "$err"
fi

# 9. The tool and a board agree (needs the checker).
if [[ -z $checker ]]; then
    echo "root-bundle test: no checker given: what a board makes of the files isn't tested"
else
    ca=(-days 3650 -addext "basicConstraints=critical,CA:TRUE")
    cert p521.pem "Test Root P-521" -newkey ec -pkeyopt ec_paramgen_curve:P-521 "${ca[@]}"
    cert r4096.pem "Test Root RSA 4096" -newkey rsa:4096 "${ca[@]}"
    cert zero.pem "Test Root Serial 0" "${ec[@]}" -set_serial 0 \
        -addext "basicConstraints=critical,CA:TRUE"
    for f in p521 r4096 zero; do
        [[ -s $store/$f.pem ]] || fail "openssl couldn't make $f.pem"
    done
    [[ $(openssl x509 -in "$store/zero.pem" -noout -serial 2>/dev/null) == serial=00 ]] ||
        fail "zero.pem: its serial number isn't 0"

    # Every kind the tool writes: a board uses them all.
    kinds=(a b c p521 r4096 zero)
    : > "$tmp/kinds.list"
    for f in "${kinds[@]}"; do
        echo "$(fp "$f.pem")  $f" >> "$tmp/kinds.list"
    done
    run "$tmp/kinds.list"
    if [[ $status -ne 0 || -n $err ]]; then
        fail "every kind of usable root: status $status, or some were skipped" "$out$err"
    else
        status=0
        seen=$("$checker" "$tmp/out.pem" 2>&1) || status=$?
        if [[ $status -ne 0 || $(grep -c ' usable$' <<<"$seen") -ne ${#kinds[@]} ]]; then
            fail "every kind of usable root: a board wouldn't use all ${#kinds[@]}" "$seen"
        fi
    fi

    # Every kind the tool skips (case 3): a board would refuse each, were it in the file.
    unusable=(leaf weak curve p224 nosign)
    [[ -e $store/old.pem ]] && unusable+=(old)
    [[ -e $store/future.pem ]] && unusable+=(future)
    for f in "${unusable[@]}"; do
        status=0
        seen=$("$checker" "$store/$f.pem" 2>&1) || status=$?
        if [[ $status -ne 1 ]] || ! grep -q '^ 1\. REFUSED: ' <<<"$seen"; then
            fail "$f.pem: the tool skips it, but a board would use it" "$seen"
        fi
    done

    # A file the board can't read at all is refused, not passed.
    status=0
    "$checker" "$tmp/good.list" >/dev/null 2>&1 || status=$?
    [[ $status -eq 1 ]] || fail "the checker on a file that isn't certificates: status $status"

    # The repository's list against this computer's roots: what the tool writes, a board uses.
    system=/etc/ssl/certs
    if [[ ! -d $system ]]; then
        echo "root-bundle test: no $system here: the repository's list isn't run against real roots"
    else
        status=0
        out=$("$tool" -s "$system" -o "$tmp/system.pem" 2>"$tmp/err") || status=$?
        if [[ $status -eq 1 ]]; then
            echo "root-bundle test: $system has none of the listed roots: nothing to check"
        elif [[ $status -ne 0 ]]; then
            fail "tools/root-bundle.list against $system: status $status" "$(cat "$tmp/err")"
        else
            written=$(grep -c 'BEGIN CERTIFICATE' "$tmp/system.pem")
            status=0
            seen=$("$checker" "$tmp/system.pem" 2>&1) || status=$?
            if [[ $status -ne 0 || $(grep -c ' usable$' <<<"$seen") -ne $written ]]; then
                fail "tools/root-bundle.list against $system: a board wouldn't use all $written" \
                     "$out"$'\n'"$seen"
            else
                echo "root-bundle test: $written root(s) from $system load as a board loads them"
            fi
        fi
    fi
fi

if [[ $failed -eq 0 ]]; then
    echo "root bundle: all checks passed"
fi
exit "$failed"
