#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Put the manual pages' archive (man/pages.tar.gz) on a board's SD card over SFTP, into the inbox
# /var/inbox/man.tgz: tools/man-install.sh [user@]<host>. The board must trust your SSH key
# (`key add`). Then, on the board's console:
#
#   mv /var/inbox/man.tgz /var/conf/man.tgz
#   man install --from /var/conf/man.tgz
#   rm /var/conf/man.tgz
#
# installs the pages into /sys/man. SFTP can't write /sys or /var/conf, where only root writes, and
# `man install --from` takes its file only from there (docs/design/users.md §8.1): the console
# moves the upload in, installs from it and removes it (`mv` replaces nothing, so a copy left
# there would stop the next upload). The other way is `man install` on the board, which downloads
# the archive from GitHub.

set -euo pipefail
cd "$(dirname "$0")/.."
host=${1:?usage: tools/man-install.sh [user@]<host>}
tools/man-bundle.sh --check >/dev/null 2>&1 || {
    echo "man/pages.tar.gz is out of date: run tools/man-bundle.sh first" >&2
    exit 1
}
# Written beside it and renamed into place: a copy cut short leaves no half archive to install.
if ! sftp -b - "$host" <<'SFTP'
-mkdir /var/inbox
put man/pages.tar.gz /var/inbox/man.tgz.part
-rm /var/inbox/man.tgz
rename /var/inbox/man.tgz.part /var/inbox/man.tgz
SFTP
then
    echo "couldn't put the archive in /var/inbox. If the card has no /var, make it on the" >&2
    echo "console: mkdir /var, then mkdir /var/inbox" >&2
    exit 1
fi
echo "put the archive in /var/inbox/man.tgz on $host; now, on its console:"
echo "  mv /var/inbox/man.tgz /var/conf/man.tgz"
echo "  man install --from /var/conf/man.tgz"
echo "  rm /var/conf/man.tgz"
