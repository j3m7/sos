#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The release gate (issue #658), run by .github/workflows/release.yml before anything is built:
# a release is a tag on main whose commit passed CI. Checks, for TAG at COMMIT:
#
#   1. TAG is a release name: vMAJOR.MINOR.PATCH, or a candidate vMAJOR.MINOR.PATCH-rc.N.
#   2. (a real tag) TAG is an annotated tag with a message (the upgrade notes and known issues
#      the release notes carry); it names COMMIT; and its signature verifies against
#      keys/allowed_signers as main has it (origin/main), not as the tagged commit has it.
#   3. COMMIT is on main's first-parent line (a commit that was main's tip: a merge, never a
#      pull request's own commit, whose checks ran on refs/pull/N/merge, another tree; #892),
#      or, for a patch release vX.Y.Z with Z > 0, on release/vX.Y's first-parent line. A patch
#      release also needs the line's release vX.Y.0: an annotated tag on main's first-parent
#      line that COMMIT descends from; and GitHub must report release/vX.Y as a protected
#      branch.
#   4. COMMIT's CI passed: each of the required checks (REQUIRED below, the same 9 contexts
#      main's branch protection requires) has a run on that commit whose conclusion is success.
#   5. (a real tag) COMMIT's man/pages.tar.gz is current: it is rebuilt for a release only, and a
#      released image's `man install` gets the archive of its own commit.
#
#   tools/release/gate.sh [--dry-run] TAG COMMIT
#
# --dry-run: TAG is a stand-in (a pull request or workflow_dispatch trying the workflow), so 2 and 5
# are skipped. 1, 3 and 4 still run; the workflow passes the newest main commit in the branch for
# COMMIT, and a check still running there (queued, in progress), or not there yet while others run,
# is not judged.
#
# Needs git with origin/main and any origin/release/* fetched (full history), ssh-keygen (to
# verify the tag), and the gh CLI with GH_TOKEN (checks: read, contents: read).
# Prints what it checked; exits 0 when every check passed, 1 when one failed, 2 on bad usage.
# On success it also prints "prerelease=true|false": every v0.x release and every candidate is
# a pre-release on GitHub until 1.0.

set -uo pipefail
usage='tools/release/gate.sh [--dry-run] TAG COMMIT'
cd "$(dirname "$0")/../.." || exit 2

# CI's required checks (.github/workflows/ci.yml job names; GitHub repository settings, "main
# requires 9 CI checks"). Change both together.
REQUIRED=("host tests and lint" "host tests (Fortify)" "clang-tidy" "features 1/6" "features 2/6"
          "features 3/6" "features 4/6" "features 5/6" "features 6/6")

dry=false
if [[ ${1:-} == --dry-run ]]; then
    dry=true
    shift
fi
if [[ $# -ne 2 ]]; then
    echo "usage: $usage" >&2
    exit 2
fi
tag=$1 commit=$2
failed=0
signers=$(mktemp)
pages=$(mktemp -d)
trap 'rm -rf "$signers" "$pages"' EXIT
fail() { echo "gate: FAIL: $*"; failed=1; }
# on_line <commit> <ref>: the commit was the ref's tip once (its first-parent line, #892). grep
# reads the whole list: with -q it would stop at the match, and rev-list's SIGPIPE would fail the
# pipeline (pipefail) in a long history.
on_line() { git rev-list --first-parent "$2" | grep -xF "$1" >/dev/null; }
ok() { echo "gate: ok: $*"; }

# 1. The name.
num='(0|[1-9][0-9]*)'
if [[ $tag =~ ^v$num\.$num\.$num(-rc\.[1-9][0-9]*)?$ ]]; then
    ok "$tag is a release name"
else
    fail "$tag is not vMAJOR.MINOR.PATCH or vMAJOR.MINOR.PATCH-rc.N"
fi

full=$(git rev-parse --verify -q "$commit^{commit}") || { fail "no commit $commit here"; exit 1; }

# 2. The tag itself.
if ! $dry; then
    if [[ $(git cat-file -t "refs/tags/$tag" 2>/dev/null) != tag ]]; then
        fail "$tag is not an annotated tag (git tag -s makes one, signed)"
    else
        body=$(git cat-file tag "refs/tags/$tag")
        if [[ $(git rev-parse "refs/tags/$tag^{commit}") != "$full" ]]; then
            fail "$tag names $(git rev-parse --short=12 "refs/tags/$tag^{commit}"), not ${full:0:12}"
        fi
        if ! grep -qE '^-----BEGIN (PGP|SSH) SIGNATURE-----$' <<<"$body"; then
            fail "$tag has no signature (tag it with git tag -s)"
        elif ! git show origin/main:keys/allowed_signers >"$signers" 2>/dev/null ||
             [[ ! -s $signers ]]; then
            fail "no keys/allowed_signers on origin/main to verify $tag against"
        elif out=$(git -c gpg.ssh.allowedSignersFile="$signers" verify-tag "$tag" 2>&1); then
            ok "$tag is signed by a key in main's keys/allowed_signers: $(grep -m1 '^Good' <<<"$out")"
        else
            fail "$tag's signature doesn't verify against main's keys/allowed_signers: $(tail -1 <<<"$out")"
        fi
        # The message: after the header and its blank line, before the signature, past the
        # subject line. The release notes carry it.
        notes=$(sed -e '1,/^$/d' -e '/^-----BEGIN .* SIGNATURE-----$/,$d' <<<"$body" | sed '1d' |
                grep -v '^[[:space:]]*$' || true)
        if [[ -n $notes ]]; then
            ok "$tag has a message for the release notes"
        else
            fail "$tag's message has nothing after its subject line: write the upgrade notes and known issues there (docs/releasing.md)"
        fi
    fi
fi

# 3. On main, or for a patch release (vX.Y.Z, Z > 0, not a candidate) on release/vX.Y: the
# branch made from vX.Y.0 when an older release needs a fix (docs/releasing.md, "Patch an older
# release").
branch=
if [[ $tag =~ ^v([0-9]+)\.([0-9]+)\.([1-9][0-9]*)$ ]]; then
    branch=release/v${BASH_REMATCH[1]}.${BASH_REMATCH[2]}
fi
if ! git rev-parse --verify -q origin/main >/dev/null; then
    fail "origin/main isn't fetched here"
elif on_line "$full" origin/main; then
    ok "${full:0:12} is on main"
elif [[ -n $branch ]] && git rev-parse --verify -q "origin/$branch" >/dev/null &&
     on_line "$full" "origin/$branch"; then
    ok "${full:0:12} is on $branch (a patch release)"
    # The line's first release: what the branch was made from (docs/releasing.md).
    base=${branch#release/}.0
    if [[ $(git cat-file -t "refs/tags/$base" 2>/dev/null) != tag ]]; then
        fail "$branch has no release $base (an annotated tag) to patch"
    elif ! on_line "$(git rev-parse "refs/tags/$base^{commit}")" origin/main; then
        fail "$base is not on main"
    elif ! git merge-base --is-ancestor "refs/tags/$base^{commit}" "$full"; then
        fail "${full:0:12} doesn't descend from $base"
    else
        ok "${full:0:12} descends from $base, on main"
    fi
    repo=${GITHUB_REPOSITORY:-$(gh repo view --json nameWithOwner -q .nameWithOwner 2>/dev/null)}
    if prot=$(gh api "repos/$repo/branches/$branch" -q .protected 2>&1) && [[ $prot == true ]]; then
        ok "$branch is a protected branch"
    else
        fail "$branch is not a protected branch on GitHub (protected: $prot): protect release/* first (docs/releasing.md)"
    fi
elif git merge-base --is-ancestor "$full" origin/main ||
     { [[ -n $branch ]] && git rev-parse --verify -q "origin/$branch" >/dev/null &&
       git merge-base --is-ancestor "$full" "origin/$branch"; }; then
    fail "${full:0:12} is in the history of ${branch:+$branch or }main but was never its tip: a pull request's own commit, which CI checked merged into another tree. Tag the merge commit (git log --first-parent)"
elif [[ -n $branch ]]; then
    fail "${full:0:12} is on neither main nor $branch"
else
    fail "${full:0:12} is not on main (origin/main doesn't contain it; only a patch release vX.Y.Z, Z > 0, may come from release/vX.Y)"
fi

# 4. CI on that commit. The check runs GitHub keeps for it, the newest of each name.
repo=${GITHUB_REPOSITORY:-$(gh repo view --json nameWithOwner -q .nameWithOwner 2>/dev/null)}
if ! runs=$(gh api --paginate "repos/$repo/commits/$full/check-runs?filter=latest&per_page=100" \
            -q '.check_runs[] | "\(.name)\t\(.status)\t\(.conclusion)"' 2>&1); then
    fail "can't read the checks of ${full:0:12}: $runs"
else
    # Is a CI job on the commit still to finish? Those jobs appear as the ones they need finish
    # (clang-tidy after its six parts), so until then a missing check may still come. Only ci.yml's
    # count: a dry run started by hand has its own gate job on the commit, and a fuzz or MSan run
    # may be there.
    running=false
    awk -F'\t' '$1 ~ /^(what the PR changes$|host tests (and lint|\(Fortify\))$|clang-tidy|features)/ &&
                 $2 != "completed" { found = 1 } END { exit !found }' <<<"$runs" && running=true
    for name in "${REQUIRED[@]}"; do
        line=$(awk -F'\t' -v n="$name" '$1 == n' <<<"$runs" | head -1)
        if [[ -z $line ]] && $dry && $running; then
            ok "CI check \"$name\" not there yet on ${full:0:12}, whose checks still run: not judged in a dry run"
        elif [[ -z $line ]]; then
            fail "CI check \"$name\" never ran on ${full:0:12}"
        elif [[ $line == *$'\tcompleted\tsuccess' ]]; then
            ok "CI check \"$name\" passed"
        elif $dry && [[ $(cut -f2 <<<"$line") != completed ]]; then
            # A dry run checks the newest main commit in the branch, whose CI may still be
            # running just after a merge: not judged. A real release needs it finished.
            ok "CI check \"$name\" still running on ${full:0:12}: not judged in a dry run"
        else
            fail "CI check \"$name\" on ${full:0:12}: $(cut -f2,3 <<<"$line" | tr '\t' ' ')"
        fi
    done
fi

# 5. The manual pages' archive, as the commit has it (not the working tree).
if ! $dry; then
    if ! git archive "$full" man docs/commands.md tools/man-bundle.sh tools/man-docs.py |
            tar -x -C "$pages"; then
        fail "can't read the manual pages of ${full:0:12}"
    elif out=$(bash "$pages/tools/man-bundle.sh" --check-archive 2>&1); then
        ok "the manual pages and their archive are current"
    else
        fail "the manual pages of ${full:0:12} (docs/releasing.md, step 0):"$'\n'"$out"
    fi
fi

if ((failed)); then
    echo "gate: $tag at ${full:0:12} is NOT releasable"
    exit 1
fi
if [[ $tag == v0.* || $tag == *-rc.* ]]; then
    echo "prerelease=true"
else
    echo "prerelease=false"
fi
echo "gate: $tag at ${full:0:12} passed"
