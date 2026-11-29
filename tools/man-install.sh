#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Put the manual pages' bundle (man/pages.bundle) on a board's SD card over SFTP, into the inbox
# /var/inbox/man.bundle: tools/man-install.sh [user@]<host>. The board must trust your SSH key
# (`key add`). Then, on the board's console:
#
#   man install --from /var/inbox/man.bundle
#
# installs the pages into /sys/man and removes the inbox file. /sys can't be written over SFTP,
# and only the console may name the source of what goes there (docs/design/fs-layout.md §3.1).
# The other way is `man install` on the board, which downloads the bundle from GitHub.

set -euo pipefail
cd "$(dirname "$0")/.."
host=${1:?usage: tools/man-install.sh [user@]<host>}
tools/man-bundle.sh --check >/dev/null 2>&1 || {
    echo "man/pages.bundle is out of date: run tools/man-bundle.sh first" >&2
    exit 1
}
# Written beside it and renamed into place: a copy cut short leaves no half bundle to install.
if ! sftp -b - "$host" <<'SFTP'
-mkdir /var/inbox
put man/pages.bundle /var/inbox/man.bundle.part
-rm /var/inbox/man.bundle
rename /var/inbox/man.bundle.part /var/inbox/man.bundle
SFTP
then
    echo "couldn't put the bundle in /var/inbox. If the card has no /var, make it on the" >&2
    echo "console: mkdir /var, then mkdir /var/inbox" >&2
    exit 1
fi
echo "put the bundle in /var/inbox/man.bundle on $host; now, on its console:"
echo "  man install --from /var/inbox/man.bundle"
