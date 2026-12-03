#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Refuses private keys in the repository (#502, audit F244). The repository is public, so a key
# committed once is published for good. Two checks:
#   - no file holds a private key, except the published test keys in ALLOWED below:
#       - a "-----BEGIN ... PRIVATE KEY-----" marker (PEM, OpenSSH's too), anywhere on its line
#         (indented, quoted, after a BOM, in a binary file), with a base64 body within the next
#         lines: a marker alone, as tests quote it, is no key;
#       - a GnuPG secret key block's marker (PGP below), anywhere;
#       - a PuTTY key;
#       - a DER private key (PKCS#1, PKCS#8, encrypted PKCS#8, SEC1), by its first bytes;
#       - a file named like a key container (*.der, *.p8, *.pk8, *.key, *.p12, *.pfx, *.ppk,
#         *.jks, *.keystore), whatever it holds;
#   - keys/ holds only those keys, its README.md and the release key's public half (PUBLIC
#     below), so a production key can't sit beside them looking like one of them.
#
#   tools/lint-keys.sh            the working tree: tracked files and untracked ones git doesn't
#                                 ignore (`just lint`, CI)
#   tools/lint-keys.sh --cached   what is staged (the pre-commit hook)
#
# Exits 0 when clean, 1 naming each file and the fix, 2 if git can't read the repository.

set -euo pipefail
cd "$(dirname "$0")/.."
# A git that can't read this repository (no repository, or one git refuses as not the user's)
# would make every check below find nothing: say so instead.
if ! git rev-parse --git-dir >/dev/null; then
    echo "lint-keys: git can't read the repository at $PWD" >&2
    exit 2
fi

# Private keys published on purpose: anyone may use them, so they guard nothing
# (keys/README.md, tests/fuzz/keys/README.md). Add one only for the same reason.
ALLOWED=(
    keys/dev-INSECURE-1.pem
    keys/dev-INSECURE-2.pem
    tests/fuzz/keys/user-INSECURE-ecdsa
    tests/fuzz/keys/user-INSECURE-ed25519
)
# Public files in keys/: the release tag signing key and the allowed_signers file that verifies
# tags with it (docs/releasing.md, step 7). The private-key check above still covers them.
PUBLIC=(
    keys/README.md
    keys/release-signing.pub
    keys/allowed_signers
)
MARKER='-----BEGIN ([A-Z0-9]+ )*PRIVATE KEY( BLOCK)?-----'
PUTTY='^PuTTY-User-Key-File-'
PGP='-----BEGIN PGP PRIVATE KEY'' BLOCK-----'   # split, so this line isn't one
# A key body: a run of base64, longer than any quoted marker test's stand-in.
BODY='[A-Za-z0-9+/]{40,}'
KEYNAME='\.(der|p8|pk8|key|p12|pfx|ppk|jks|keystore)$'

case "${1:-}" in
    --cached) where=(--cached); files=(git ls-files -z --cached) ;;
    "") where=(--untracked); files=(git ls-files -z --cached --others --exclude-standard) ;;
    *) echo "usage: tools/lint-keys.sh [--cached]" >&2; exit 2 ;;
esac

allowed() {
    local a
    for a in "${ALLOWED[@]}"; do
        [[ $1 == "$a" ]] && return 0
    done
    return 1
}

public() {
    local a
    for a in "${PUBLIC[@]}"; do
        [[ $1 == "$a" ]] && return 0
    done
    return 1
}

# content <file>: the file as this run checks it (the index with --cached, else the tree).
content() {
    if [[ ${where[0]} == --cached ]]; then git show ":$1"; else cat -- "$1"; fi
}

bad=()
# Markers, binary files included (-a); fixed strings find the candidates fast. A marker counts when a base64 body follows within 4 lines
# (an encrypted PEM key has Proc-Type and DEK-Info lines first) or on its own line (a key in one
# string with \n escapes).
while IFS= read -r -d '' f; do
    allowed "$f" && continue
    # The marker's line and the 4 after it (and PuTTY/PGP's own lines), from one read.
    hits=$(content "$f" | LC_ALL=C grep -a -E -A4 -e "$MARKER" -e "$PUTTY" -e "$PGP" || true)
    if LC_ALL=C grep -a -q -E -e "$PUTTY" -e "$PGP" -e "$BODY" <<<"$hits"; then
        bad+=("$f: holds a private key")
    fi
done < <(git grep -z -l -a -F "${where[@]}" -e 'PRIVATE KEY' -e 'PuTTY-User-Key-File-' || true)
# Names that only key containers have; and DER keys, by their first bytes, in the files git
# takes for binary (not in the text list), read by one python3 (from the index with --cached).
declare -A text=()
while IFS= read -r -d '' f; do
    text[$f]=1
done < <(git grep -z -l -I "${where[@]}" -e '' || true)
# Submodules are listed too: not files of this repository.
while IFS= read -r -d '' f; do
    text[${f#*$'\t'}]=1
done < <(git ls-files -z -s | grep -z '^160000 ' || true)
while IFS= read -r -d '' f; do
    allowed "$f" || bad+=("$f: is named like a key file")
done < <("${files[@]}" | grep -z -i -E -e "$KEYNAME" || true)
binary=()
while IFS= read -r -d '' f; do
    [[ -z ${text[$f]:-} ]] && ! allowed "$f" && binary+=("$f")
done < <("${files[@]}")
# PKCS#1 and PKCS#8 (version 0, then a key or an algorithm), SEC1 (version 1, then the key) and
# encrypted PKCS#8 (PBES2): a SEQUENCE with one of those at its start.
der_py='
import re, subprocess, sys, threading
der = re.compile(rb"\x30(?:\x82..|\x81.|[\x00-\x7f])(?:\x02\x01\x00[\x30\x02]|\x02\x01\x01\x04"
                 rb"|\x30.\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x05\x0d)", re.S)
names = [n for n in sys.stdin.buffer.read().split(b"\0") if n]
if sys.argv[1] == "--cached":
    git = subprocess.Popen(["git", "cat-file", "--batch"], stdin=subprocess.PIPE,
                           stdout=subprocess.PIPE)
    # The names go in from a thread while the objects are read here: written all at once, a
    # pipe filled by large objects would block both sides.
    def feed():
        for n in names:
            git.stdin.write(b":" + n + b"\n")
        git.stdin.close()
    threading.Thread(target=feed, daemon=True).start()
    heads = []
    for n in names:
        info = git.stdout.readline().split()
        if len(info) != 3:
            heads.append(b"")
            continue
        data = git.stdout.read(int(info[2]) + 1)
        heads.append(data[:32])
    git.wait()
else:
    heads = []
    for n in names:
        try:
            with open(n, "rb") as f:
                heads.append(f.read(32))
        except OSError:
            heads.append(b"")       # listed, but deleted from the tree
for n, h in zip(names, heads):
    if der.match(h):
        sys.stdout.buffer.write(n + b"\0")
'
if ((${#binary[@]})); then
    while IFS= read -r -d '' f; do
        bad+=("$f: holds a private key (DER)")
    done < <(printf '%s\0' "${binary[@]}" | python3 -I -c "$der_py" "${where[0]}")
fi
while IFS= read -r -d '' f; do
    public "$f" || allowed "$f" || bad+=("$f: keys/ is for the published dev keys only")
done < <("${files[@]}" -- keys/)

[[ ${#bad[@]} -eq 0 ]] && exit 0
printf 'lint-keys: %s\n' "${bad[@]}" >&2
cat >&2 <<'EOF'
lint-keys: never commit a private key: the repository is public. Unstage it with
  git rm --cached <file>
and keep the key outside the repository (docs/security/decisions.md, decision 4).
EOF
exit 1
