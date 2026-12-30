#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The board's `sign` and `verify` (docs/design/signing.md §10) against picotool, on a real image: what
# `sign` makes, picotool must find right; what picotool seals from the unsealed ELF, `verify` must find
# right; and the two must be the same file but for r and s. With a key made here, thrown away after.
#
#   tools/sign-cross.sh <sign_host> <picotool> <dir>
#
# <sign_host>: tests/CMakeLists.txt's program. <dir>: a build, with sos.bin and sos.unsealed.elf.

set -euo pipefail
[[ $# == 3 ]] || { echo "usage: $0 <sign_host> <picotool> <dir>" >&2; exit 2; }
host=$1 picotool=$2 dir=$3
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/sign-cross.XXXXXX")
trap 'rm -rf "$work"' EXIT
fail() { echo "sign-cross: $dir: $*" >&2; exit 1; }

(umask 077 && openssl ecparam -name secp256k1 -genkey -noout -out "$work/key.pem")
"$host" sign "$dir/sos.bin" "$work/ours.bin" "$work/key.pem" >"$work/log" 2>&1 || { cat "$work/log" >&2; fail "'sign' failed"; }
"$picotool" info -b "$work/ours.bin" >"$work/info" 2>&1 || true
for what in hash signature; do
    grep -Eq "^ *$what: *verified" "$work/info" ||
        { cat "$work/info" >&2; fail "picotool doesn't take what 'sign' made"; }
done

PICOTOOL=$picotool "$root/tools/release/seal.sh" "$dir/sos.unsealed.elf" "$work/key.pem" "$work/pt" >"$work/log" 2>&1 ||
    { cat "$work/log" >&2; fail "picotool couldn't seal it"; }
"$host" verify "$work/pt/sos.bin" "$work/key.pem" >"$work/log" 2>&1 || { cat "$work/log" >&2; fail "'verify' doesn't take what picotool made"; }

python3 -I - "$work/ours.bin" "$work/pt/sos.bin" <<'PY' || fail "'sign' and picotool wrote different images"
import sys
a, b = (open(p, "rb").read() for p in sys.argv[1:])
sig = a.rfind(bytes.fromhex("09210001")) + 4 + 64          # SIGNATURE, then the key
sys.exit(not (len(a) == len(b) and a[:sig] == b[:sig] and a[sig + 64:] == b[sig + 64:]))
PY
