#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the shell script check: tools/lint-shell.sh over a tree and over named files, and
# .githooks/pre-commit refusing a commit that adds or changes a script shellcheck faults, and
# only such a commit. It runs in a scratch repository of its own (copies of the hook, the scripts
# it runs and .shellcheckrc), never in this checkout. Needs shellcheck. Exits with the number of
# failed checks.
#
# Usage: tools/test/lint-shell-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

# A git of its own: no global settings (no signing), an author. And no repository handed down:
# under `git rebase -x` or a hook, GIT_DIR would point every git here at the real one.
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=init.defaultBranch GIT_CONFIG_VALUE_0=main
export GIT_CONFIG_KEY_1=commit.gpgsign GIT_CONFIG_VALUE_1=false
unset SHELLCHECK_OPTS                    # the caller's own options would change the findings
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
silent() {                              # silent <what> <text>: it doesn't
    if grep -qF -- "$2" "$tmp/out"; then
        echo "FAIL: $1: \"$2\" in:"
        sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
    fi
}
# good <file>, bad <file>: a script shellcheck passes, and one it faults (SC2086).
# shellcheck disable=SC2016  # the scripts' own $1, written as it is
good() { printf '#!/usr/bin/env bash\necho "$1"\n' > "$r/$1"; }
# shellcheck disable=SC2016
bad() { printf '#!/usr/bin/env bash\necho $1\n' > "$r/$1"; }
commits() { git -C "$r" rev-list --count HEAD; }

r=$tmp/repo
q git init "$r"
mkdir -p "$r/tools" "$r/.githooks" "$r/docs"
cp "$root/tools/lint-shell.sh" "$root/tools/lint-keys.sh" "$r/tools/"   # what the hook runs
cp "$root/.githooks/pre-commit" "$r/.githooks/"
cp "$root/.shellcheckrc" "$r/"
good tools/ok.sh
echo text > "$r/docs/notes.md"
q git -C "$r" add -A
q git -C "$r" commit -m base
q git -C "$r" config core.hooksPath .githooks
check "a clean tree passes" 0 bash "$r/tools/lint-shell.sh"

# A new script with a fault: refused, naming it. One without .sh is a script too.
bad tools/new.sh
q git -C "$r" add -A
check "the hook refuses a new script with a fault" 1 git -C "$r" commit -m new
says "the hook" "tools/new.sh"
says "the hook" "SC2086"
says "the hook" "pre-commit: shellcheck found problems"
check "nothing was committed" 0 bash -c "[[ \$(git -C '$r' rev-list --count HEAD) == 1 ]]"
q git -C "$r" rm -f --cached tools/new.sh
rm "$r/tools/new.sh"
bad tools/run
q git -C "$r" add -A
check "the hook refuses a faulty script without .sh in its name" 1 git -C "$r" commit -m run
says "the hook" "tools/run"
q git -C "$r" rm -f --cached tools/run
rm "$r/tools/run"
bad "tools/two words.sh"
q git -C "$r" add -A
check "a name with a space is checked as one file" 1 git -C "$r" commit -m space
says "the hook" "two words.sh"
q git -C "$r" rm -f --cached "tools/two words.sh"
rm "$r/tools/two words.sh"

# A script that reads another by a fixed path, one the commit doesn't change: checked with it,
# as the tree check does, so its variables are known.
printf '#!/usr/bin/env bash\nexport greeting=hello\n' > "$r/tools/lib.sh"
q git -C "$r" add -A
check "a script others read commits" 0 git -C "$r" commit -m lib
# shellcheck disable=SC2016  # the script's own variable
printf '#!/usr/bin/env bash\n. tools/lib.sh\necho "$greeting"\n' > "$r/tools/use.sh"
q git -C "$r" add -A
check "a script that reads an unchanged one commits" 0 git -C "$r" commit -m use
check "and the tree check agrees" 0 bash "$r/tools/lint-shell.sh"

# A variable of the caller's named as the hook's own: its directory is left alone.
mkdir "$tmp/keep"
echo '# a comment' >> "$r/tools/ok.sh"
q git -C "$r" add -A
check "a commit with tmp, tzc and sc set by the caller" 0 \
    env tmp="$tmp/keep" tzc="$tmp/keep" sc="$tmp/keep" git -C "$r" commit -m env
check "the caller's directory is still there" 0 test -d "$tmp/keep"

# The user's own grep settings don't hide a script from the hook.
q git -C "$r" config grep.patternType fixed
bad tools/fixed.sh
q git -C "$r" add -A
check "grep.patternType=fixed: a faulty script is still refused" 1 git -C "$r" commit -m fixed-strings
says "the hook" "tools/fixed.sh"
q git -C "$r" config --unset grep.patternType
q git -C "$r" rm -f --cached tools/fixed.sh
rm "$r/tools/fixed.sh"

# What is staged is what is checked, not the working tree.
bad tools/staged.sh
q git -C "$r" add -A
good tools/staged.sh
check "a staged fault is refused though the working tree has the fix" 1 git -C "$r" commit -m staged
q git -C "$r" add -A
bad tools/staged.sh
check "a staged fix commits though the working tree has the fault" 0 git -C "$r" commit -m staged
good tools/staged.sh

# A faulty script that got in without the hook: the tree check finds it, but a commit that
# doesn't touch it goes through, whether it changes another script or none.
bad tools/old.sh
q git -C "$r" add -A
q git -C "$r" commit --no-verify -m slipped
n=$(commits)
check "the tree check finds a fault already committed" 1 bash "$r/tools/lint-shell.sh"
says "the tree check" "tools/old.sh"
echo more >> "$r/docs/notes.md"
q git -C "$r" add -A
check "a commit of no script passes beside it" 0 git -C "$r" commit -m notes
echo '# a comment' >> "$r/tools/ok.sh"
q git -C "$r" add -A
check "a commit of another script passes beside it" 0 git -C "$r" commit -m ok
check "both were committed" 0 bash -c "[[ \$(git -C '$r' rev-list --count HEAD) == $((n + 2)) ]]"

# A change to the settings, or to the script that picks and checks: every script is checked.
echo '# a comment' >> "$r/.shellcheckrc"
q git -C "$r" add -A
check "a change to .shellcheckrc checks every script" 1 git -C "$r" commit -m rc
says "the hook" "tools/old.sh"
q git -C "$r" reset --hard
q git -C "$r" mv .shellcheckrc rc.old
check "moving .shellcheckrc away checks every script too" 1 git -C "$r" commit -m moved
says "the hook" "tools/old.sh"
q git -C "$r" reset --hard
echo '# a comment' >> "$r/tools/lint-shell.sh"
q git -C "$r" add -A
check "a change to tools/lint-shell.sh checks every script" 1 git -C "$r" commit -m lint
says "the hook" "tools/old.sh"
q git -C "$r" reset --hard

# The faulty script itself: changed and still faulty, refused; fixed, committed; then removed.
echo '# a comment' >> "$r/tools/old.sh"
q git -C "$r" add -A
check "a change that leaves the fault is refused" 1 git -C "$r" commit -m still
good tools/old.sh
q git -C "$r" add -A
check "the fix commits" 0 git -C "$r" commit -m fixed
check "the tree is clean again" 0 bash "$r/tools/lint-shell.sh"
q git -C "$r" rm tools/old.sh
check "removing a script commits" 0 git -C "$r" commit -m removed

# tools/lint-shell.sh <dir> --only: of the files named, those that are scripts.
bad tools/x.sh
check "--only with a faulty script" 1 bash "$r/tools/lint-shell.sh" "$r" --only tools/x.sh docs/notes.md
says "--only" "tools/x.sh"
check "--only with other files" 0 bash "$r/tools/lint-shell.sh" "$r" --only tools/ok.sh docs/notes.md
check "--only with a file that isn't there" 0 bash "$r/tools/lint-shell.sh" "$r" --only tools/gone.sh
check "--only with no file checks nothing" 0 bash "$r/tools/lint-shell.sh" "$r" --only
check "a directory outside any repository: every script under it" 1 \
    env GIT_CEILING_DIRECTORIES="$tmp" bash -c "mkdir '$tmp/plain' && cp -r '$r/tools' '$tmp/plain/' &&
        bash '$r/tools/lint-shell.sh' '$tmp/plain'"
says "the directory check" "tools/x.sh"
check "a second argument that isn't --only" 1 bash "$r/tools/lint-shell.sh" "$r" tools/x.sh
says "a wrong call" "tools/lint-shell.sh <dir> --only"

# Without shellcheck: the hook says the scripts weren't checked and lets the commit through, and
# says nothing when the commit has no script. A PATH without it: each directory that has one,
# replaced by links to everything else there.
nosc=''
IFS=: read -ra dirs <<<"$PATH"
for d in "${dirs[@]}"; do
    if [[ -e $d/shellcheck ]]; then
        m=$(mktemp -d "$tmp/bin.XXXXXX")
        find "$d/" -mindepth 1 -maxdepth 1 ! -name shellcheck -exec ln -s -t "$m" {} +
        d=$m
    fi
    nosc+=${nosc:+:}$d
done
check "no shellcheck on that PATH" 1 env PATH="$nosc" bash -c 'command -v shellcheck'
check "no shellcheck: the tree check exits 2" 2 env PATH="$nosc" bash "$r/tools/lint-shell.sh"
says "the tree check" "shellcheck isn't installed"
q git -C "$r" add -A
check "no shellcheck: a faulty script commits" 0 env PATH="$nosc" git -C "$r" commit -m unchecked
says "the hook" "shellcheck isn't installed; the shell scripts weren't checked"
echo more >> "$r/docs/notes.md"
q git -C "$r" add -A
check "no shellcheck: a commit of no script" 0 env PATH="$nosc" git -C "$r" commit -m notes
silent "the hook" "shellcheck"

[[ $failed -eq 0 ]] && echo "lint-shell: all checks passed"
exit "$failed"
