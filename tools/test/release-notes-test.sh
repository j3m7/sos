#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the release notes, tools/release/notes.sh, in a scratch repository of its own (a copy
# of the script and the release key's public half): the upgrade facts (the settings' format is
# compared with the last release that isn't a candidate, and a candidate also with the one
# before it), and the download check they print, run offline. Exits with the number of failed
# checks.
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
printf '| Library | Version | Commit |\n|---|---|---|\n| Pico SDK | 2.3.1 | 0123456789abcdef0123456789abcdef01234567 |\n' >"$tmp/deps.md"
q git init -q "$repo"
# shellcheck disable=SC2329 # called through q
g() { git -C "$repo" "$@"; }
# release <schema> <tag>: a commit writing that schema, tagged (annotated); "format N": settings records.
release() {
    if [[ $1 == format* ]]; then
        echo '#define CONFIG_MAX_KEYS 8' >"$repo/src/core/config.h"
        printf '#define SETREC_FORMAT       %su\n' "${1#format }" >"$repo/src/core/setrec.h"
    else
        printf '#define CONFIG_SCHEMA %s\n' "$1" >"$repo/src/core/config.h"
    fi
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
        sed -n '/^### Upgrade facts$/,/^### What this release holds$/p' | grep '^- ' >"$tmp/got"
    printf '%s\n' "$@" >"$tmp/want"
    if ! diff -u "$tmp/want" "$tmp/got" >"$tmp/diff"; then
        echo "FAIL: $what:"
        sed 's/^/    /' "$tmp/diff"
        failed=$((failed + 1))
    fi
}
same() { echo "- $1 wrote the same: going back to $1 keeps the configuration."; }
lost() {
    echo "- **$1 wrote config schema $2: going back to $1 or older loses the saved configuration** (back up the config sectors first, docs/configuration.md)."
}
writes() { echo "- Saved configuration: this release writes config schema $1."; }
records() { echo "- Saved configuration: this release writes settings format $1."; }
unread() { echo "- **This release can't read what $1 saved:** set the board up or provision it again."; }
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
release "format 1" v0.2.2
facts "the change to settings records" v0.2.2 "$(records 1)" "$(lost v0.2.1 13)" "$(unread v0.2.1)"
release "format 1" v0.2.3
facts "the same records" v0.2.3 "$(records 1)" "$(same v0.2.2)"
# No image (build-targets.md §7 phase 2): the notes say how to build each target, with the Pico
# SDK's commit from the dependency table, and refuse a table without it.
notes=$("$repo/tools/release/notes.sh" v0.2.1 v0.2.1 "$tmp/deps.md" 2>&1)
# shellcheck disable=SC2016 # backquotes as the notes print them
for want in '**No firmware image.**' 'git -C pico-sdk checkout -q 0123456789abcdef0123456789abcdef01234567' \
            'tools/release/build.sh release v0.2.1 dist --describe v0.2.1' \
            'tools/release/build.sh plus2w v0.2.1 dist --describe v0.2.1' '`sos-v0.2.1-source.tar.gz`'; do
    if ! grep -qF -- "$want" <<<"$notes"; then
        echo "FAIL: the notes lack: $want"
        failed=$((failed + 1))
    fi
done
if grep -qE 'sos-v0\.2\.1-[a-z0-9]+\.(uf2|bin|elf)`' <<<"$(sed '/^### Building$/,$d' <<<"$notes")"; then
    echo "FAIL: the notes list an image among the release's files"
    failed=$((failed + 1))
fi
# Every target the release workflow builds is one build.sh takes and one the notes say how to
# build, and the other way round (release-dev is build.sh's, for testing, never a target).
matrix=$(sed -nE 's/^ *preset: \[(.*)\]$/\1/p' "$root/.github/workflows/release.yml" | tr -d ' ' |
         tr ',' '\n' | sort)
# shellcheck disable=SC2016 # build.sh's line as written
takes=$(sed -nE 's/^ *echo "build: \$preset is not a release preset \((.*)\)" >&2$/\1/p' \
            "$root/tools/release/build.sh" | tr -d ' ' | tr ',' '\n' | grep -vx release-dev | sort)
told=$(grep -oE 'tools/release/build\.sh [a-z0-9-]+ v0\.2\.1' <<<"$notes" | awk '{print $2}' | sort)
if [[ -z $matrix || $matrix != "$takes" || $matrix != "$told" ]]; then
    echo "FAIL: the workflow builds [${matrix//$'\n'/ }], build.sh takes [${takes//$'\n'/ }]," \
         "the notes tell [${told//$'\n'/ }]: one list"
    failed=$((failed + 1))
fi
echo "| a | b |" >"$tmp/nosdk.md"
if "$repo/tools/release/notes.sh" v0.2.1 v0.2.1 "$tmp/nosdk.md" >/dev/null 2>&1; then
    echo "FAIL: the notes take a dependency table without the Pico SDK's commit"
    failed=$((failed + 1))
fi

# The download check the notes print, run as a reader would (the clone of GitHub replaced by one
# of the scratch repository, gh by a stub that verifies a file only when --source-digest is the
# commit $want): a tag signed with a key main's keys/allowed_signers holds checks every file
# against its commit; one main doesn't trust checks none (the commit stays empty).
key=$tmp/release_key
q ssh-keygen -q -t ed25519 -N '' -C t -f "$key"
q ssh-keygen -q -t ed25519 -N '' -C t -f "$tmp/other_key"
signers() { echo "sos-release $(cut -d' ' -f1,2 "$1.pub")" >"$repo/keys/allowed_signers"; q g add -A; q g commit -qm "signers"; }
signers "$key"
q g -c gpg.format=ssh -c user.signingkey="$key" tag -s -m "SOS v0.3.0" -m "Upgrade notes: none." v0.3.0
# The commit the reader's check should print: the full hash, as the workflow's HEAD resolves.
tagged=$(g rev-parse 'v0.3.0^{commit}')
for rev in HEAD v0.3.0 "${tagged:0:12}"; do
    line=$("$repo/tools/release/notes.sh" v0.3.0 "$rev" "$tmp/deps.md" 2>&1 |
           grep -F 'then print `' || true)
    if [[ $line != *"then print \`$tagged\`."* ]]; then
        echo "FAIL: the notes given $rev print another commit: $line"
        failed=$((failed + 1))
    fi
done
if "$repo/tools/release/notes.sh" v0.3.0 HEAD^ "$tmp/deps.md" >/dev/null 2>&1; then
    echo "FAIL: the notes take a commit that isn't the tag's"
    failed=$((failed + 1))
fi
mkdir -p "$tmp/bin"
cat >"$tmp/bin/gh" <<'GH'
#!/usr/bin/env bash
echo "$*" >>"$GH_LOG"
while [[ $# -gt 0 ]]; do
    [[ $1 == --source-digest ]] && [[ -n ${2:-} && $2 == "$want" ]] && exit 0
    shift
done
exit 1
GH
chmod +x "$tmp/bin/gh"
# check <what> <want> <pattern>...: the check in a fresh directory beside a fresh clone; every
# pattern (grep -E) found in its output, and none of the !-prefixed ones.
check() {
    local what=$1 dl=$tmp/dl fence='```'
    export want=$2 GH_LOG=$tmp/gh.log
    shift 2
    rm -rf "$dl" "$GH_LOG"
    mkdir -p "$dl"
    : >"$GH_LOG"
    q git clone -q "$repo" "$dl/sos"
    touch "$dl/sos-v0.3.0-a.bin" "$dl/sos-v0.3.0-b.bin"
    "$repo/tools/release/notes.sh" v0.3.0 v0.3.0 "$tmp/deps.md" 2>/dev/null |
        sed -n '/^Check what you downloaded/,/^### Dependencies/p' |
        sed -n "/^${fence}sh\$/,/^${fence}\$/p" | grep -v "^$fence" | grep -v '^git clone' >"$tmp/check.sh"
    (cd "$dl" && PATH=$tmp/bin:$PATH bash "$tmp/check.sh") >"$tmp/out" 2>&1
    local p how
    for p in "$@"; do
        if [[ $p == !* ]]; then
            grep -qE -- "${p#!}" "$tmp/out" || continue
            how="has"
        else
            ! grep -qE -- "$p" "$tmp/out" || continue
            how="lacks"
        fi
        echo "FAIL: $what: the output $how '${p#!}':"
        sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
    done
}
check "the download check, the tag signed by a key main trusts" "$tagged" \
    '^verified: sos-v0.3.0-a.bin$' '^verified: sos-v0.3.0-b.bin$' '^all files verified$' '!NOT VERIFIED'
check "the download check pins the tag's commit" 0000000000000000000000000000000000000000 \
    '^NOT VERIFIED: sos-v0.3.0-a.bin$' '!all files verified'
signers "$tmp/other_key"
check "the download check, the tag signed by a key main doesn't trust" "$tagged" \
    "^NOT VERIFIED: the tag's signature didn't check$" '!^verified:' '!all files verified'
if [[ -s $tmp/gh.log ]]; then
    echo "FAIL: the download check ran gh for a tag whose signature didn't check"
    failed=$((failed + 1))
fi

[[ $failed -eq 0 ]] && echo "release notes: all checks passed"
exit "$failed"
