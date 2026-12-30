#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/root-lookup.sh: a root in the store is found, one that isn't is not, and one this
# computer trusts for another purpose only is said to be that and still not found (#1100). The
# store is a scratch directory of certificates made here, and p11-kit's `trust` a stand-in.
# Exits with the number of failed checks.
#
# Usage: tools/test/root-lookup-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tool=$root/tools/root-lookup.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/store" "$tmp/bin" "$tmp/tmp"
export TMPDIR=$tmp/tmp
failed=0

cert() {    # <file> <common name>: a self-signed certificate; prints its SHA-256
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout /dev/null -days 30 \
        -subj "/CN=$2" -out "$1" 2>/dev/null
    openssl x509 -in "$1" -noout -fingerprint -sha256 | cut -d= -f2
}
server=$(cert "$tmp/store/server.pem" "Server Root")
mail=$(cert "$tmp/mail.pem" "Mail Root")
both=$(cert "$tmp/both.pem" "Mail and Server Root")
unknown=$(cert "$tmp/unknown.pem" "Unknown Root")

# trust extract --format=pem-bundle --filter=ca-anchors --purpose=<purpose> <file>
cat >"$tmp/bin/trust" <<END
#!/usr/bin/env bash
[[ ! -e $tmp/broken ]] || exit 1
out=\${!#}
[[ ! -e $tmp/broken-server || "\$*" != *--purpose=server-auth* ]] || exit 1
case "\$*" in
    *--filter=ca-anchors*--purpose=email*) cat "$tmp/both.pem" "$tmp/mail.pem" ;;
    *--filter=ca-anchors*--purpose=client-auth*) cat "$tmp/mail.pem" ;;
    *--filter=ca-anchors*--purpose=server-auth*) cat "$tmp/store/server.pem" "$tmp/both.pem" ;;
esac >"\$out"
END
chmod +x "$tmp/bin/trust"

# check <what> <status> <pattern wanted, or !pattern> <fingerprint>
check() {
    local out status bad=0
    out=$(PATH=$tmp/bin:$PATH "$tool" -d "$tmp/store" "$4" 2>&1)
    status=$?
    [[ $status == "$2" ]] || bad=1
    if [[ $3 == !* ]]; then
        ! grep -q -- "${3#!}" <<<"$out" || bad=1
    else
        grep -q -- "$3" <<<"$out" || bad=1
    fi
    if (( bad )); then
        printf 'FAIL: %s (exit status %s)\n%s\n' "$1" "$status" "$out"
        failed=$((failed + 1))
    fi
}

check "a root in the store" 0 "^Server Root  (" "$server"
check "found: other purposes aren't looked at" 0 '!only' "$server"
check "for other purposes only" 1 "^Mail Root: trusted for email, client-auth only, not server auth$" "$mail"
check "... is not in the store" 1 "^not in your trust store" "$mail"
check "... also by its first 16 digits" 1 "^Mail Root: trusted for" "$(tr -d : <<<"$mail" | cut -c1-16)"
check "for servers too, but not in the store" 1 '!only' "$both"
check "an unknown root" 1 '!trusted for' "$unknown"
check "an unknown root isn't in the store" 1 "^not in your trust store" "$unknown"
check "fewer than 16 digits" 2 "^usage" "${mail:0:20}"
touch "$tmp/broken-server"
check "trust fails for servers only: no claim about them" 1 '!only' "$both"
touch "$tmp/broken"
check "trust fails: not found, nothing more" 1 '!only' "$mail"
[[ -z $(ls -A "$tmp/tmp") ]] || { echo "FAIL: files left behind"; failed=$((failed + 1)); }

(( failed )) || echo "all passed"
exit "$failed"
