#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the release notes' upgrade facts, tools/release/notes.sh, in a scratch repository of
# its own (a copy of the script and the release key's public half): the config schema is
# compared with the last release that isn't a candidate, and a candidate also with the one
# before it. Exits with the number of failed checks.
#
# Usage: tools/test/release-notes-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=3 GIT_CONFIG_KEY_0=init.defaultBranch GIT_CONFIG_VALUE_0=main
export GIT_CONFIG_KEY_1=commit.gpgsign GIT_CONFIG_VALUE_1=false
export GIT_CONFIG_KEY_2=tag.gpgsign GIT_CONFIG_VALUE_2=false
q() { "$@" >/dev/null 2>&1; }

command -v ssh-keygen >/dev/null || { echo "FAIL: release notes test needs ssh-keygen"; exit 1; }
repo=$tmp/repo
mkdir -p "$repo/tools/release" "$repo/keys" "$repo/src/core"
cp "$root/tools/release/notes.sh" "$repo/tools/release/"
cp "$root/keys/release-signing.pub" "$repo/keys/"
echo "| a | b |" >"$tmp/deps.md"
q git init -q "$repo"
# shellcheck disable=SC2329 # called through q
g() { git -C "$repo" "$@"; }
# release <schema> <tag>: a commit writing that schema, tagged (annotated).
release() {
    printf '#define CONFIG_SCHEMA %s\n' "$1" >"$repo/src/core/config.h"
    echo "$2" >>"$repo/log"
    q g add -A
    q g commit -qm "$2"
    q g tag -a -m "SOS $2" -m "Upgrade notes: none." "$2"
}
# facts <what> <tag> <line>...: notes.sh's upgrade facts for <tag> are exactly these lines.
facts() {
    local what=$1 tag=$2
    shift 2
    "$repo/tools/release/notes.sh" "$tag" "$tag" "$tmp/deps.md" 2>&1 |
        sed -n '/^### Upgrade facts$/,/^### Images$/p' | grep '^- ' >"$tmp/got"
    printf '%s\n' "$@" >"$tmp/want"
    if ! diff -u "$tmp/want" "$tmp/got" >"$tmp/diff"; then
        echo "FAIL: $what:"
        sed 's/^/    /' "$tmp/diff"
        failed=$((failed + 1))
    fi
}
same() { echo "- $1 wrote the same schema: going back to $1 keeps the configuration."; }
lost() {
    echo "- **$1 wrote schema $2: going back to $1 or older loses the saved configuration** (back up the config sectors first, docs/configuration.md)."
}
writes() { echo "- Saved configuration: this release writes config schema $1."; }
first="- The first release: no earlier one to compare with."

release 12 v0.1.0-rc.1
facts "the first candidate" v0.1.0-rc.1 "$(writes 12)" "$first"
release 12 v0.1.0-rc.2
facts "a second candidate, no release yet" v0.1.0-rc.2 "$(writes 12)" "$first" "$(same v0.1.0-rc.1)"
q g tag -a -m "SOS v0.1.0" -m "Upgrade notes: none." v0.1.0      # on rc.2's commit
facts "the first release, on its candidate's commit" v0.1.0 "$(writes 12)" "$first"
release 13 v0.2.0-rc.1
facts "a candidate after a schema bump" v0.2.0-rc.1 "$(writes 13)" "$(lost v0.1.0 12)"
release 13 v0.2.0-rc.2
facts "a second candidate after a bump" v0.2.0-rc.2 "$(writes 13)" "$(lost v0.1.0 12)" \
    "$(same v0.2.0-rc.1)"
release 13 v0.2.0
facts "a release after its candidates (#776)" v0.2.0 "$(writes 13)" "$(lost v0.1.0 12)"
release 13 v0.2.1
facts "a patch release, same schema" v0.2.1 "$(writes 13)" "$(same v0.2.0)"

[[ $failed -eq 0 ]] && echo "release notes: all checks passed"
exit "$failed"
