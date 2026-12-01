#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Refuses private keys in the repository (#502, audit F244). The repository is public, so a key
# committed once is published for good. Two checks:
#   - no file holds a private key (a PEM "-----BEGIN ... PRIVATE KEY-----" line, which covers
#     OpenSSH's too, or a PuTTY key), except the published test keys in ALLOWED below;
#   - keys/ holds only those keys and its README.md, so a production key can't sit beside them
#     looking like one of them.
#
#   tools/lint-keys.sh            the working tree: tracked files and untracked ones git doesn't
#                                 ignore (`just lint`, CI)
#   tools/lint-keys.sh --cached   what is staged (the pre-commit hook)
#
# Exits 0 when clean, 1 naming each file and the fix.

set -euo pipefail
cd "$(git rev-parse --show-toplevel)"

# Private keys published on purpose: anyone may use them, so they guard nothing
# (keys/README.md, tests/fuzz/keys/README.md). Add one only for the same reason.
ALLOWED=(
    keys/dev-INSECURE-1.pem
    keys/dev-INSECURE-2.pem
    tests/fuzz/keys/user-INSECURE-ecdsa
    tests/fuzz/keys/user-INSECURE-ed25519
)
PATTERN='^-----BEGIN ([A-Z0-9]+ )*PRIVATE KEY-----|^PuTTY-User-Key-File-'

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

bad=()
while IFS= read -r -d '' f; do
    allowed "$f" || bad+=("$f: holds a private key")
done < <(git grep -z -l -I -E "${where[@]}" -e "$PATTERN" || true)
while IFS= read -r -d '' f; do
    [[ $f == keys/README.md ]] || allowed "$f" || bad+=("$f: keys/ is for the published dev keys only")
done < <("${files[@]}" -- keys/)

[[ ${#bad[@]} -eq 0 ]] && exit 0
printf 'lint-keys: %s\n' "${bad[@]}" >&2
cat >&2 <<'EOF'
lint-keys: never commit a private key: the repository is public. Unstage it with
  git rm --cached <file>
and keep the key outside the repository (docs/security/decisions.md, decision 4).
EOF
exit 1
