#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Install the manual pages' archive (man/pages.tar.gz) on a board's SD card from this machine:
# tools/man-install.sh root@<host>. It needs root, because /var/conf and /sys are where only root
# writes (docs/design/users.md §7, §8.1): the board must trust your SSH key for root (`key add
# root <key>` on its console, or as root). It
#
#   1. puts the archive in /var/conf/man.tgz over SFTP, written beside it and renamed into place,
#      so a copy cut short leaves no half archive;
#   2. has root run `man install --from /var/conf/man.tgz` and then `rm /var/conf/man.tgz`, over one
#      `ssh -T` session, each line after the previous one has ended;
#   3. checks that the board said the pages were installed, and exits non-zero if not.
#
# No other user can have changed a file in /var/conf, so there is no hash to check. With any other
# login it says that root is needed and stops before it touches the board. The other way is
# `man install` on the board, which downloads the archive from GitHub.

set -euo pipefail
cd "$(dirname "$0")/.."
target=${1:?usage: tools/man-install.sh root@<host>}
# The name ssh will log in with: the one given, or the one its config picks for the host.
login=$(ssh -G "$target" 2>/dev/null | awk '$1 == "user" { print $2; exit }')
if [[ $login != root ]]; then
    echo "man-install: the pages go to /sys/man through /var/conf, which only root may write." >&2
    echo "Log in as root: tools/man-install.sh root@${target#*@}" >&2
    echo "(the board must trust your key for root: 'key add root <key>' on its console)" >&2
    exit 2
fi
host=${target#*@}
tools/man-bundle.sh --check >/dev/null 2>&1 || {
    echo "man/pages.tar.gz is out of date: run tools/man-bundle.sh first" >&2
    exit 1
}
# Written beside it and renamed into place; the rm and mkdir lines may fail (nothing there yet).
if ! sftp -b - "root@$host" <<'SFTP'
-mkdir /var
-mkdir /var/conf
put man/pages.tar.gz /var/conf/man.tgz.part
-rm /var/conf/man.tgz
rename /var/conf/man.tgz.part /var/conf/man.tgz
SFTP
then
    echo "man-install: couldn't put the archive in /var/conf on $host" >&2
    exit 1
fi
# The install, then the copy removed: `man install --from` keeps the file, and a copy left there
# would be installed again by the next --from of the same name.
exec tools/board/rootrun.py "root@$host" \
    "man install --from /var/conf/man.tgz" 'man install: [0-9]+ pages? installed in /sys/man$' \
    "rm /var/conf/man.tgz" ""
