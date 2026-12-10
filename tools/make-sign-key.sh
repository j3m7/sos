#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Make a firmware signing key for your own boards: a secp256k1 private key in PEM form, as
# picotool's seal and the RP2350's secure boot take it, readable by you alone, outside the
# repository. Prints its hash (the SHA-256 of the public key's 64 raw bytes: what a board's OTP
# holds, `bootkey` prints and boards.conf's `key =` takes) and the local.cmake line that makes
# the build sign with it, and offers to add that line. docs/development.md, "Signed builds".
#
#   tools/make-sign-key.sh [<file>]    default ${XDG_CONFIG_HOME:-~/.config}/sos/sos-sign.pem
#
# An existing file is never replaced. A path inside the repository is refused: *.pem is
# git-ignored there, so tools/lint-keys.sh would never see the key. This is for development
# boards and boards of your own. A production board's keys are made away from the development
# machine, never where an AI session runs (docs/security/production-runbook.md, "Make the
# signing keys"); this script is not that procedure.

set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
[[ $# -le 1 ]] || { sed -n '11p' "$0" >&2; exit 2; }
key=${1:-${XDG_CONFIG_HOME:-$HOME/.config}/sos/sos-sign.pem}
command -v openssl >/dev/null || { echo "make-sign-key: openssl isn't installed" >&2; exit 1; }

[[ ! -e $key ]] || { echo "make-sign-key: $key exists; not replaced (move it away first)" >&2; exit 1; }
dir=$(dirname "$key")
(umask 077 && mkdir -p "$dir")
logical=$(cd "$dir" && pwd)          # as given, symlinks kept: build/ on a shared folder
dir=$(cd "$dir" && pwd -P)
key=$dir/$(basename "$key")
if [[ $dir == "$root" || $dir == "$root"/* || $logical == "$root" || $logical == "$root"/* ]]; then
    echo "make-sign-key: $key is inside the repository; keep the key outside it" >&2
    echo "  (*.pem is git-ignored here, so tools/lint-keys.sh would never see it)" >&2
    exit 1
fi

tmp=$(umask 077 && mktemp "$dir/.sign-key.XXXXXX")
trap 'rm -f "$tmp"' EXIT
openssl ecparam -name secp256k1 -genkey -noout -out "$tmp"
chmod 600 "$tmp"
hash=$(openssl ec -in "$tmp" -pubout -outform DER 2>/dev/null | tail -c 64 | sha256sum | cut -c1-64)
[[ ${#hash} == 64 ]] || { echo "make-sign-key: couldn't hash the new key" >&2; exit 1; }
mv -n "$tmp" "$key"
trap - EXIT

cat <<MSG
$key: a new secp256k1 signing key, readable by you alone.
  key hash   $hash

Build with it (local.cmake, outside the recipes; -DSOS_SIGN_KEY=... on the command line wins):
  set(SOS_SIGN_KEY "$key")
List it for a board in boards.conf (\`just setup-boards\`), as the key its images must carry:
  key = $hash

Back the key up before any board's OTP holds this hash: a board with secure boot and only this
key boots nothing else, and the key can't be made again. Keep it off every shared folder.
MSG

# Offer the local.cmake line when nothing sets SOS_SIGN_KEY there yet.
local_cmake=$root/local.cmake
if [[ -t 0 ]]; then
    if [[ -e $local_cmake ]] && grep -Eq '^[[:space:]]*set[[:space:]]*\([[:space:]]*SOS_SIGN_KEY\b' "$local_cmake"; then
        echo
        echo "local.cmake already sets SOS_SIGN_KEY; change that line by hand if this key is to replace it."
    else
        echo
        read -rp "Add that set(SOS_SIGN_KEY ...) line to local.cmake (made if missing)? [Y/n] " answer
        if [[ ${answer:-y} =~ ^([yY]|[yY][eE][sS])$ ]]; then
            {
                [[ -s $local_cmake ]] && echo
                echo "# The firmware signing key (tools/make-sign-key.sh, $(date +%F)); hash $hash"
                echo "set(SOS_SIGN_KEY \"$key\")"
            } >> "$local_cmake"
            echo "local.cmake: SOS_SIGN_KEY set. Configured build directories pick it up when CMake runs again."
        fi
    fi
fi
