#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Put the time zone bundle (tz/zones.bundle) on a board's SD card over SFTP, into the inbox
# /var/inbox/zones.bundle: tools/tz-install.sh [user@]<host>. The board must trust your SSH key
# (`key add`). Then, on the board's console:
#
#   mv /var/inbox/zones.bundle /var/conf/
#   timectl zone install --from /var/conf/zones.bundle
#
# checks it, puts it in /sys/tz/zones.bundle and removes the /var/conf file. SFTP can't write /sys
# or /var/conf, where only root writes, and `timectl zone install --from` takes its file only from
# there (docs/design/users.md §8.1): the console moves the upload in. The other way is
# `timectl zone install` on the board, which downloads it from GitHub. Then `timectl zone <name>`
# on the console sets the zone (or takes its new rule).

set -euo pipefail
cd "$(dirname "$0")/.."
host=${1:?usage: tools/tz-install.sh [user@]<host>}
tools/tz-bundle.sh --check
# Written beside it and renamed into place: a copy cut short leaves no half bundle to install.
if ! sftp -b - "$host" <<'SFTP'
-mkdir /var/inbox
put tz/zones.bundle /var/inbox/zones.bundle.part
-rm /var/inbox/zones.bundle
rename /var/inbox/zones.bundle.part /var/inbox/zones.bundle
SFTP
then
    echo "couldn't put the bundle in /var/inbox. If the card has no /var, make it on the" >&2
    echo "console: mkdir /var, then mkdir /var/inbox" >&2
    exit 1
fi
echo "put tzdata $(cat tz/VERSION) in /var/inbox/zones.bundle on $host; now, on its console:"
echo "  mv /var/inbox/zones.bundle /var/conf/"
echo "  timectl zone install --from /var/conf/zones.bundle"
