#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the private-key guard (#502): tools/lint-keys.sh over a working tree and the index,
# and .githooks/pre-commit refusing a commit that stages a key. It runs in a scratch repository
# of its own (copies of the hook, the script and .gitignore), never in this checkout. Exits with
# the number of failed checks.
#
# Usage: tools/test/lint-keys-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

# A git of its own: no global settings (no signing), an author.
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=init.defaultBranch GIT_CONFIG_VALUE_0=main
export GIT_CONFIG_KEY_1=commit.gpgsign GIT_CONFIG_VALUE_1=false
q() { "$@" >/dev/null 2>&1; }

check() {                               # check <what> <expected status> <command...>
    local what=$1 want=$2
    shift 2
    "$@" >"$tmp/out" 2>&1
    local got=$?
    if [[ $got -ne $want ]]; then
        echo "FAIL: $what: exit $got, wanted $want"
        sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
    fi
}
says() {                                # says <what> <text>: the last check's output has <text>
    if ! grep -qF -- "$2" "$tmp/out"; then
        echo "FAIL: $1: no \"$2\" in:"
        sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
    fi
}

r=$tmp/repo
q git init "$r"
mkdir -p "$r/tools" "$r/.githooks" "$r/keys" "$r/tests/fuzz/keys" "$r/src"
cp "$root/tools/lint-keys.sh" "$r/tools/"
cp "$root/.githooks/pre-commit" "$r/.githooks/"
cp "$root/.gitignore" "$r/"
cp "$root/keys/dev-INSECURE-1.pem" "$root/keys/README.md" "$r/keys/"
printf '%s\n' 'const char *s = "-----BEGIN PRIVATE KEY-----";' > "$r/src/quoted.c"  # not a key
q git -C "$r" add -A
q git -C "$r" commit -m base
check "a clean tree passes" 0 bash -c "cd '$r' && tools/lint-keys.sh"
check "run from elsewhere, it checks its own repository" 0 bash "$r/tools/lint-keys.sh"
check "a clean index passes" 0 bash -c "cd '$r' && tools/lint-keys.sh --cached"

# The hook from here on; commits touch only non-script files, so shellcheck stays out of it.
q git -C "$r" config core.hooksPath .githooks

# A fresh key, untracked: `just lint` fails, naming it.
openssl genpkey -algorithm ed25519 -out "$r/src/stray" 2>/dev/null
check "an untracked key fails the tree check" 1 bash -c "cd '$r' && tools/lint-keys.sh"
says "the tree check" "src/stray: holds a private key"
check "run from elsewhere, it still finds it" 1 bash -c "cd '$tmp' && bash '$r/tools/lint-keys.sh'"
check "an unstaged key leaves the index clean" 0 bash -c "cd '$r' && tools/lint-keys.sh --cached"

# Staged: the hook refuses the commit, with the path and the fix.
q git -C "$r" add src/stray
check "the hook refuses a staged key" 1 git -C "$r" commit -m key
says "the hook" "src/stray: holds a private key"
says "the hook" "git rm --cached <file>"
check "nothing was committed" 0 bash -c "[[ \$(git -C '$r' rev-list --count HEAD) == 1 ]]"
q git -C "$r" rm --cached src/stray
rm "$r/src/stray"

# An OpenSSH key and an encrypted PKCS#8 one are keys too.
cp "$root/tests/fuzz/keys/user-INSECURE-ed25519" "$r/src/id"     # an OpenSSH key, not listed here
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -aes-128-cbc -pass pass:x \
    -out "$r/src/enc" 2>/dev/null
q git -C "$r" add -f src/id src/enc
check "the hook refuses OpenSSH and encrypted keys" 1 git -C "$r" commit -m keys
says "OpenSSH" "src/id: holds a private key"
says "encrypted" "src/enc: holds a private key"
q git -C "$r" rm -q --cached src/id src/enc
rm -f "$r/src/id" "$r/src/enc"

# .gitignore keeps `git add .` from staging one named like a key; the dev keys stay addable.
openssl genpkey -algorithm ed25519 -out "$r/prod.pem" 2>/dev/null
cp "$r/prod.pem" "$r/keys/dev-INSECURE-3.pem"
q git -C "$r" add .
check "git add . skips *.pem" 1 bash -c "git -C '$r' diff --cached --name-only | grep -qx prod.pem"

# keys/ holds only the listed keys: a new one there is refused even though its name passes
# .gitignore.
check "the hook refuses a new file in keys/" 1 git -C "$r" commit -m dev3
says "keys/" "keys/dev-INSECURE-3.pem"
q git -C "$r" rm -q --cached keys/dev-INSECURE-3.pem
rm -f "$r/keys/dev-INSECURE-3.pem" "$r/prod.pem"
echo "not a key" > "$r/keys/notes.txt"
q git -C "$r" add -f keys/notes.txt
check "keys/ takes no other files" 1 git -C "$r" commit -m notes
says "keys/ other file" "keys/notes.txt: keys/ is for the published dev keys only"
q git -C "$r" rm -q --cached keys/notes.txt
rm "$r/keys/notes.txt"

# A change to a listed dev key commits.
echo "# a comment line" >> "$r/keys/dev-INSECURE-1.pem"
q git -C "$r" add keys/dev-INSECURE-1.pem
check "a listed dev key commits" 0 git -C "$r" commit -m dev1
check "and the tree passes" 0 bash -c "cd '$r' && tools/lint-keys.sh"

# The release key's public half and allowed_signers belong in keys/; a private key put there
# under that name is still refused.
cp "$root/keys/release-signing.pub" "$root/keys/allowed_signers" "$r/keys/"
q git -C "$r" add keys/release-signing.pub keys/allowed_signers
check "the release key's public files commit" 0 git -C "$r" commit -m release-pub
cp "$root/tests/fuzz/keys/user-INSECURE-ed25519" "$r/keys/release-signing.pub"
q git -C "$r" add keys/release-signing.pub
check "a private key named release-signing.pub is refused" 1 git -C "$r" commit -m swap
says "private key in keys/" "keys/release-signing.pub: holds a private key"
q git -C "$r" checkout -q HEAD -- keys/release-signing.pub

# A copy of the script outside any repository fails loudly rather than finding nothing.
mkdir -p "$tmp/norepo/tools"
cp "$root/tools/lint-keys.sh" "$tmp/norepo/tools/"
check "no repository: exit 2" 2 env GIT_CEILING_DIRECTORIES="$tmp" bash "$tmp/norepo/tools/lint-keys.sh"
says "no repository" "git can't read the repository"

[[ $failed -eq 0 ]] && echo "lint-keys: all checks passed"
exit "$failed"
