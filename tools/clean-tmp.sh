#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Removes what stopped runs of our tests and tools left in $TMPDIR (or /tmp): this user's files and
# directories with a name only ours have, nothing in them changed for a day. A run that ends by itself
# removes its own, but for the logs of failed `just pr-ready` steps, which stay that day.
# `just test` and `just pr-ready` start with it.
#
# Usage: tools/clean-tmp.sh

set -uo pipefail
dir=${TMPDIR:-/tmp}
# The names as mkstemp(), mktemp and Python's tempfile end them, so that one given by hand (perm-soak-dev1) stays.
names=()
for n in sos-{ext4-,ext4-place-,mkfs-,fscheck-,lua-file-,box-}'??????' sos_test_{gzw_,tar_}'??????' sos_test_tar_'??????'.arc \
    sos-{run-,bench-}'????????' {perm-soak-,torture-,stack918-,card-bench-test-}'????????' \
    {sshc-test-,sftpc-,test_make.,mailapp,sign-cross.,pr-ready.}'??????'; do
    names+=(-o -name "$n")
done
find "$dir/" -mindepth 1 -maxdepth 1 -user "$(id -u)" -mmin +1440 \( -type f -o -type d \) \( "${names[@]:1}" \) -print0 2>/dev/null |
    while IFS= read -r -d '' path; do
        # A directory's own time doesn't show a file rewritten in it: a soak of days is in use.
        [[ -z $(find "$path" -mmin -1440 -print -quit 2>/dev/null) ]] && rm -rf -- "$path"
    done
exit 0
