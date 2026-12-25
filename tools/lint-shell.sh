#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Runs shellcheck on the repository's shell scripts: every tracked file whose first line is a
# sh or bash shebang (tools/*.sh, tools/test/, tools/host/pico-vm-attach, .githooks/pre-commit).
# Settings in .shellcheckrc.
#
#   tools/lint-shell.sh                      check the scripts in the working tree (`just lint`)
#   tools/lint-shell.sh <dir>                check the scripts under <dir>, a checkout of the
#                                            repository
#   tools/lint-shell.sh <dir> --only [<file>...]
#                                            of the files named, paths in <dir>, check those that
#                                            are scripts (the pre-commit hook: the files a commit
#                                            adds or changes, in a copy of the staged tree)
#
# A file that a script takes in (`.`, `source`) by a fixed path, from the repository's top, is
# read by shellcheck whether or not that file is being checked itself (.shellcheckrc,
# external-sources): so one script alone gets the findings it gets among them all. The file's own
# findings are reported only when it is checked itself.
#
# Exits 0 when clean or when there is no script to check, 1 with shellcheck's findings (or
# called wrongly), 2 when there are scripts and no shellcheck installed to check them.

set -euo pipefail
only=false
names=()
if [[ ${2:-} == --only ]]; then
    only=true
    names=("${@:3}")
elif (($# > 1)); then
    sed -n '/^#   tools\/lint-shell.sh /,/^#$/s/^# \{0,1\}//p' "$0" >&2
    exit 1
fi
cd "${1:-$(dirname "$0")/..}"

# The candidates' first lines are read here, with no program started for each: the repository
# has some 3000 files, and a head and a grep for every one took longer than shellcheck itself.
shebang='^#!.*(/|env )(ba)?sh($|[^[:alnum:]_])'
scripts=()
while IFS= read -r -d '' f; do
    [[ -f $f ]] || continue
    first=''
    IFS= read -r first < "$f" || true       # no newline in the file: still its first line
    [[ $first =~ $shebang ]] && scripts+=("$f")
done < <(if $only; then
             ((${#names[@]} == 0)) || printf '%s\0' "${names[@]}"
         elif git rev-parse --git-dir >/dev/null 2>&1; then
             git ls-files -z
         else
             find . -type f -print0
         fi)
[[ ${#scripts[@]} -eq 0 ]] && exit 0

if ! command -v shellcheck >/dev/null; then
    echo "lint-shell: shellcheck isn't installed (https://www.shellcheck.net/)" >&2
    exit 2
fi
shellcheck -- "${scripts[@]}"
