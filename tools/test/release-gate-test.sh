#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the release gate, tools/release/gate.sh (issue #658), in a scratch repository of its
# own (a copy of the script), with a stand-in gh that answers the check-runs query from a file:
# no network, nothing signed (a "signed" tag is written with git mktag and a fake signature
# block; the gate only looks for one). Exits with the number of failed checks.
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
q git init -q "$repo"
g() { git -C "$repo" "$@"; }
commit() { echo "$1" >>"$repo/f"; q g add -A; q g commit -qm "$1"; g rev-parse HEAD; }

# gh: the check runs of a commit, from $tmp/runs (name<TAB>status<TAB>conclusion per line);
# exit 1 with a message when $tmp/runs-error exists.
cat >"$tmp/bin/gh" <<'GH'
#!/usr/bin/env bash
[[ -f $RUNS.error ]] && { echo "HTTP 403: rate limited" >&2; exit 1; }
cat "$RUNS"
GH
chmod +x "$tmp/bin/gh"
export PATH="$tmp/bin:$PATH" RUNS=$tmp/runs
green() {
    : >"$tmp/runs"
    for n in "host tests and lint" "clang-tidy" "features 1/6" "features 2/6" "features 3/6" \
             "features 4/6" "features 5/6" "features 6/6"; do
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

# signed_tag <name> <commit> <message...>: an annotated tag with a signature block, unsigned.
signed_tag() {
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
signed_tag v0.1.0 "$c1" "SOS v0.1.0" "" "Upgrade notes: none." "Known issues: none."
check "a signed tag with notes" 0 v0.1.0 "$c1"
says "a signed tag with notes" "is annotated and signed"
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

# A patch release from release/vX.Y: c3 is on side, not main.
g update-ref refs/remotes/origin/release/v0.1 "$c3"
check "a patch release on its release branch" 0 --dry-run v0.1.1 "$c3"
says "a patch release on its release branch" "is on release/v0.1 (a patch release)"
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

check "no arguments" 2
check "one argument" 2 v0.1.0

[[ $failed -eq 0 ]] && echo "release gate: all checks passed"
exit "$failed"
