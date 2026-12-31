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
find "$dir/" -mindepth 1 -maxdepth 1 -user "$(id -u)" -mmin +1440 \( \
    -type f \( -name 'sos-ext4-*' -o -name 'pr-ready.??????' \) -o \
    -type d \( -name 'sos-ext4-??????' -o -name 'sos-run-*' -o -name 'perm-soak-*' -o -name 'test_make.??????' \
               -o -name 'mailapp??????' \) \) -print0 2>/dev/null |
    while IFS= read -r -d '' path; do
        # A directory's own time doesn't show a file rewritten in it: a soak of days is in use.
        [[ -z $(find "$path" -mmin -1440 -print -quit 2>/dev/null) ]] && rm -rf -- "$path"
    done
exit 0
