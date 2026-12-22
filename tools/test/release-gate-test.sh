#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the release gate, tools/release/gate.sh (issue #658), in a scratch repository of its
# own (a copy of the script), with a stand-in gh that answers the check-runs and branch queries
# from files: no network. Tags are signed with SSH keys made for the test: one in the scratch
# main's keys/allowed_signers, one not. Needs ssh-keygen. Exits with the number of failed checks.
#
# Usage: tools/test/release-gate-test.sh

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
export GITHUB_REPOSITORY=test/sos
q() { "$@" >/dev/null 2>&1; }

repo=$tmp/repo
mkdir -p "$repo/tools/release" "$tmp/bin"
cp "$root/tools/release/gate.sh" "$repo/tools/release/"
# The pages' check, stood in for: it refuses a commit that has man/stale.
mkdir -p "$repo/man" "$repo/docs"
touch "$repo/man/a.txt" "$repo/docs/commands.md" "$repo/tools/man-docs.py"
cat >"$repo/tools/man-bundle.sh" <<'BUNDLE'
[[ $1 == --check-archive ]] || exit 2
[[ ! -e $(dirname "$0")/../man/stale ]] || {
    echo "man/pages.tar.gz is out of date"; echo "man-docs: docs/commands.md current"; exit 1; }
echo "man: 1 pages, archive current"
BUNDLE
q git init -q "$repo"
command -v ssh-keygen >/dev/null || { echo "FAIL: release gate test needs ssh-keygen"; exit 1; }
# Two signing keys: "release", named in main's keys/allowed_signers, and "other", not.
for k in release other; do
    ssh-keygen -q -t ed25519 -N '' -C "$k" -f "$tmp/$k" || exit 1
done
mkdir -p "$repo/keys"
echo "sos-release namespaces=\"git\" $(cut -d' ' -f1,2 "$tmp/release.pub")" >"$repo/keys/allowed_signers"
g() { git -C "$repo" "$@"; }
commit() { echo "$1" >>"$repo/f"; q g add -A; q g commit -qm "$1"; g rev-parse HEAD; }
# commit_own <name>: a commit to a file of its own, so that branches made with it merge cleanly.
commit_own() { echo "$1" >"$repo/$1"; q g add -A; q g commit -qm "$1"; g rev-parse HEAD; }

# gh: a branch's "protected" from $RUNS.protected (true unless that file says otherwise);
# otherwise the check runs of a commit, from $tmp/runs (name<TAB>status<TAB>conclusion per
# line); exit 1 with a message when $tmp/runs-error exists.
cat >"$tmp/bin/gh" <<'GH'
#!/usr/bin/env bash
if [[ $* == *repos/*/branches/* ]]; then
    [[ -f $RUNS.protected ]] && { cat "$RUNS.protected"; exit 0; }
    echo true; exit 0
fi
[[ -f $RUNS.error ]] && { echo "HTTP 403: rate limited" >&2; exit 1; }
cat "$RUNS"
GH
chmod +x "$tmp/bin/gh"
export PATH="$tmp/bin:$PATH" RUNS=$tmp/runs
green() {
    : >"$tmp/runs"
    for n in "host tests and lint" "host tests (Fortify)" "clang-tidy" "features 1/6" \
             "features 2/6" "features 3/6" "features 4/6" "features 5/6" "features 6/6"; do
        printf '%s\tcompleted\tsuccess\n' "$n" >>"$tmp/runs"
    done
}

check() {                               # check <what> <expected status> <gate args...>
    local what=$1 want=$2
    shift 2
    "$repo/tools/release/gate.sh" "$@" >"$tmp/out" 2>&1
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

# fake_tag <name> <commit> <message...>: an annotated tag with a signature block typed in, not
# a signature.
fake_tag() {
    local name=$1 c=$2
    shift 2
    {
        printf 'object %s\ntype commit\ntag %s\ntagger t <t@t> 1764547200 +0000\n\n' "$c" "$name"
        printf '%s\n' "$@"
        printf -- '-----BEGIN SSH SIGNATURE-----\nAAAA\n-----END SSH SIGNATURE-----\n'
    } >"$tmp/tagobj"
    local obj
    obj=$(git -C "$repo" mktag <"$tmp/tagobj") || { echo "mktag failed"; exit 1; }
    g update-ref "refs/tags/$name" "$obj"
}
# signed_tag [--key release|other] <name> <commit> <message...>: a tag signed with a test key
# (release by default), one -m per message paragraph.
signed_tag() {
    local key=release
    if [[ $1 == --key ]]; then key=$2; shift 2; fi
    local name=$1 c=$2 m=()
    shift 2
    for p in "$@"; do [[ -n $p ]] && m+=(-m "$p"); done
    q g -c gpg.format=ssh -c user.signingkey="$tmp/$key" tag -s "${m[@]}" "$name" "$c" ||
        { echo "signing $name failed"; exit 1; }
}

c1=$(commit one)
g update-ref refs/remotes/origin/main "$c1"
green

# The names.
check "a release" 0 --dry-run v0.1.0 "$c1"
says "a release" "prerelease=true"
check "a candidate" 0 --dry-run v1.2.3-rc.4 "$c1"
says "a candidate" "prerelease=true"
check "1.0 and later" 0 --dry-run v1.0.0 "$c1"
says "1.0 and later" "prerelease=false"
for bad in 0.1.0 v0.1 v0.1.0.1 v01.0.0 v0.1.0-beta v0.1.0-rc.0 v0.1.0-rc1 "v0.1.0 " V0.1.0; do
    check "the name \"$bad\"" 1 --dry-run "$bad" "$c1"
    says "the name \"$bad\"" "is not vMAJOR.MINOR.PATCH"
done

# The tag itself (not in a dry run).
q g tag v0.1.0 "$c1"
check "a lightweight tag" 1 v0.1.0 "$c1"
says "a lightweight tag" "not an annotated tag"
q g tag -d v0.1.0
q g tag -a -m "SOS v0.1.0" -m "Upgrade notes: none." v0.1.0 "$c1"
check "an annotated tag without a signature" 1 v0.1.0 "$c1"
says "an annotated tag without a signature" "has no signature"
q g tag -d v0.1.0
signed_tag v0.1.0 "$c1" "SOS v0.1.0"
check "a signed tag with only a subject" 1 v0.1.0 "$c1"
says "a signed tag with only a subject" "nothing after its subject line"
q g tag -d v0.1.0
fake_tag v0.1.0 "$c1" "SOS v0.1.0" "" "Upgrade notes: none."
check "a typed-in signature block" 1 v0.1.0 "$c1"
says "a typed-in signature block" "doesn't verify against main's keys/allowed_signers"
q g tag -d v0.1.0
signed_tag --key other v0.1.0 "$c1" "SOS v0.1.0" "" "Upgrade notes: none."
check "a tag signed by a key not in allowed_signers" 1 v0.1.0 "$c1"
says "a tag signed by a key not in allowed_signers" "doesn't verify against main's keys/allowed_signers"
# The commit's own allowed_signers doesn't count: only main's.
q g checkout -qb own-signers
echo "sos-release namespaces=\"git\" $(cut -d' ' -f1,2 "$tmp/other.pub")" >>"$repo/keys/allowed_signers"
q g commit -qam "trust another key"
cs=$(g rev-parse HEAD)
q g checkout -q main
q g tag -d v0.1.0
signed_tag --key other v0.1.0 "$cs" "SOS v0.1.0" "" "Upgrade notes: none."
check "a key trusted only by the tagged commit" 1 v0.1.0 "$cs"
says "a key trusted only by the tagged commit" "doesn't verify against main's keys/allowed_signers"
q g tag -d v0.1.0
signed_tag v0.1.0 "$c1" "SOS v0.1.0" "" "Upgrade notes: none." "Known issues: none."
check "a signed tag with notes" 0 v0.1.0 "$c1"
says "a signed tag with notes" "is signed by a key in main's keys/allowed_signers: Good"
c2=$(commit two)
g update-ref refs/remotes/origin/main "$c2"
check "a tag naming another commit" 1 v0.1.0 "$c2"
says "a tag naming another commit" "names ${c1:0:12}"

# On main.
q g checkout -qb side
c3=$(commit three)
q g checkout -q main
check "a commit not on main" 1 --dry-run v0.2.0 "$c3"
says "a commit not on main" "is not on main"
check "an older main commit" 0 --dry-run v0.2.0 "$c1"

# A pull request's own commit, merged with --no-ff: in main's history, never its tip (#892).
q g checkout -qb pr
cp_head=$(commit_own pr-head)
q g checkout -q main
cm_other=$(commit_own main-moved-on)
g merge -q --no-ff -m "Merge pull request" pr >/dev/null || { echo "merge failed"; exit 1; }
cmerge=$(g rev-parse HEAD)
g update-ref refs/remotes/origin/main "$cmerge"
check "a pull request's head commit" 1 --dry-run v0.2.0 "$cp_head"
says "a pull request's head commit" "is in the history of main but was never its tip"
check "the merge of that pull request" 0 --dry-run v0.2.0 "$cmerge"
check "main's commit before the merge" 0 --dry-run v0.2.0 "$cm_other"
g update-ref refs/remotes/origin/main "$c2"

# A patch release from release/vX.Y: c3 is on side, not main.
g update-ref refs/remotes/origin/release/v0.1 "$c3"
check "a patch release on its release branch" 0 --dry-run v0.1.1 "$c3"
says "a patch release on its release branch" "is on release/v0.1 (a patch release)"
says "a patch release on its release branch" "descends from v0.1.0, on main"
says "a patch release on its release branch" "release/v0.1 is a protected branch"
echo false >"$tmp/runs.protected"
check "a patch release on an unprotected branch" 1 --dry-run v0.1.1 "$c3"
says "a patch release on an unprotected branch" "release/v0.1 is not a protected branch"
rm "$tmp/runs.protected"
# A pull request's own commit on the release branch: refused as on main (#892).
q g checkout -q side
q g checkout -qb fix
cf_head=$(commit_own fix-head)
q g checkout -q side
g merge -q --no-ff -m "Merge fix" fix >/dev/null || { echo "merge failed"; exit 1; }
cf_merge=$(g rev-parse HEAD)
q g checkout -q main
g update-ref refs/remotes/origin/release/v0.1 "$cf_merge"
check "a pull request's head commit on the release branch" 1 --dry-run v0.1.1 "$cf_head"
says "a pull request's head commit on the release branch" "is in the history of release/v0.1 or main but was never its tip"
check "the merge on the release branch" 0 --dry-run v0.1.1 "$cf_merge"
g update-ref refs/remotes/origin/release/v0.1 "$c3"
q g tag -d v0.1.0
check "a patch release with no .0 release" 1 --dry-run v0.1.1 "$c3"
says "a patch release with no .0 release" "has no release v0.1.0"
q g tag v0.1.0 "$c1"
check "a patch release whose .0 is a lightweight tag" 1 --dry-run v0.1.1 "$c3"
says "a patch release whose .0 is a lightweight tag" "has no release v0.1.0"
q g tag -d v0.1.0
signed_tag v0.1.0 "$c1" "SOS v0.1.0" "" "Upgrade notes: none."
q g checkout -q --orphan unrelated
co=$(commit unrelated)
q g checkout -q -f main
g update-ref refs/remotes/origin/release/v0.1 "$co"
check "a patch release from an unrelated history" 1 --dry-run v0.1.1 "$co"
says "a patch release from an unrelated history" "doesn't descend from v0.1.0"
q g tag -d v0.1.0
signed_tag v0.1.0 "$c3" "SOS v0.1.0" "" "Upgrade notes: none."
g update-ref refs/remotes/origin/release/v0.1 "$c3"
check "a patch release whose .0 is not on main" 1 --dry-run v0.1.1 "$c3"
says "a patch release whose .0 is not on main" "v0.1.0 is not on main"
q g tag -d v0.1.0
signed_tag v0.1.0 "$c1" "SOS v0.1.0" "" "Upgrade notes: none."
check "a .0 release on a release branch" 1 --dry-run v0.1.0 "$c3"
says "a .0 release on a release branch" "is not on main"
check "a candidate on a release branch" 1 --dry-run v0.1.1-rc.1 "$c3"
says "a candidate on a release branch" "is not on main"
check "a patch release on another line's branch" 1 --dry-run v0.2.1 "$c3"
says "a patch release on another line's branch" "on neither main nor release/v0.2"
check "a patch release of a major on a minor's branch" 1 --dry-run v1.1.1 "$c3"
g update-ref -d refs/remotes/origin/release/v0.1
check "a patch release with no release branch" 1 --dry-run v0.1.1 "$c3"
says "a patch release with no release branch" "on neither main nor release/v0.1"
check "a patch release on main" 0 --dry-run v0.1.1 "$c2"
check "no such commit" 1 --dry-run v0.2.0 deadbeef
says "no such commit" "no commit deadbeef"

# CI on that commit.
green
sed -i '/clang-tidy/d' "$tmp/runs"
check "a check that never ran" 1 --dry-run v0.2.0 "$c2"
says "a check that never ran" "\"clang-tidy\" never ran"
green
sed -i '/^host tests (Fortify)\t/d' "$tmp/runs"
check "Fortify never ran" 1 --dry-run v0.2.0 "$c2"
says "Fortify never ran" "\"host tests (Fortify)\" never ran"
green
sed -i 's/^features 3\/6\tcompleted\tsuccess$/features 3\/6\tcompleted\tfailure/' "$tmp/runs"
check "a failed check" 1 --dry-run v0.2.0 "$c2"
says "a failed check" "\"features 3/6\" on ${c2:0:12}: completed failure"
green
sed -i 's/^host tests and lint\tcompleted\tsuccess$/host tests and lint\tin_progress\t/' "$tmp/runs"
check "a check still running, a real tag" 1 v0.2.0 "$c2"
says "a check still running, a real tag" "in_progress"
check "a check still running, a dry run" 0 --dry-run v0.2.0 "$c2"
says "a check still running, a dry run" "not judged in a dry run"
green
sed -i 's/^clang-tidy\tcompleted\tsuccess$/clang-tidy\tqueued\t/' "$tmp/runs"
check "a check queued, a dry run" 0 --dry-run v0.2.0 "$c2"
# A check that isn't there yet, as clang-tidy until its parts finish: a dry run waits for no one,
# a real tag is refused; and a check that failed still fails the dry run.
green
sed -i '/^clang-tidy\t/d' "$tmp/runs"
printf 'clang-tidy 1/6\tcompleted\tsuccess\nclang-tidy 2/6\tin_progress\t\n' >>"$tmp/runs"
check "a check not there yet, a dry run" 0 --dry-run v0.2.0 "$c2"
says "a check not there yet, a dry run" "\"clang-tidy\" not there yet"
check "a check not there yet, a real tag" 1 v0.2.0 "$c2"
says "a check not there yet, a real tag" "\"clang-tidy\" never ran"
sed -i 's/^features 3\/6\tcompleted\tsuccess$/features 3\/6\tcompleted\tfailure/' "$tmp/runs"
check "one failed, one not there yet, a dry run" 1 --dry-run v0.2.0 "$c2"
green
sed -i '/^clang-tidy\t/d' "$tmp/runs"
printf 'gate\tin_progress\t\nfuzz ssh\tqueued\t\nhost tests (MSan)\tin_progress\t\n' >>"$tmp/runs"
check "never ran, only other workflows running" 1 --dry-run v0.2.0 "$c2"
says "never ran, only other workflows running" "\"clang-tidy\" never ran"
green
sed -i 's/^clang-tidy\tcompleted\tsuccess$/clang-tidy\tcompleted\tfailure/' "$tmp/runs"
check "a failed check, a dry run" 1 --dry-run v0.2.0 "$c2"
green
printf 'something else\tcompleted\tfailure\n' >>"$tmp/runs"
check "a check that isn't required" 0 --dry-run v0.2.0 "$c2"
touch "$tmp/runs.error"
check "the checks can't be read" 1 --dry-run v0.2.0 "$c2"
says "the checks can't be read" "can't read the checks"
rm "$tmp/runs.error"

# The manual pages' archive, as the tagged commit has it; a dry run doesn't ask.
green
touch "$repo/man/stale"
cm=$(commit stale-pages)
g update-ref refs/remotes/origin/main "$cm"
signed_tag v0.7.0 "$cm" "SOS v0.7.0" "" "Upgrade notes: none."
check "a page archive out of date" 1 v0.7.0 "$cm"
says "a page archive out of date" "man/pages.tar.gz is out of date"
says "a page archive out of date" "(docs/releasing.md, step 0)"
check "the same, a dry run" 0 --dry-run v0.7.0 "$cm"
rm "$repo/man/stale"
check "the working tree's pages don't count" 1 v0.7.0 "$cm"

check "no arguments" 2
check "one argument" 2 v0.1.0

[[ $failed -eq 0 ]] && echo "release gate: all checks passed"
exit "$failed"
