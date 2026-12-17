#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Install the time zone bundle (tz/zones.bundle) on a board's SD card from this machine:
# tools/tz-install.sh root@<host>. It needs root, because /var/conf and /sys are where only root
# writes (docs/design/users.md §7, §8.1): the board must trust your SSH key for root (`key add
# root <key>` on its console, or as root). It
#
#   1. puts the bundle in /var/conf/zones.bundle over SFTP, written beside it and renamed into
#      place, so a copy cut short leaves no half bundle;
#   2. has root run `timectl zone install --from /var/conf/zones.bundle` over one `ssh -T` session
#      (the board checks the bundle, puts it in /sys/tz/zones.bundle and removes the /var/conf
#      file once it is in place; after a failure the file stays, and the next run replaces it);
#   3. checks that the board said the bundle was installed, and exits non-zero if not.
#
# No other user can have changed a file in /var/conf, so there is no hash to check. With any other
# login it says that root is needed and stops before it touches the board. The other way is
# `timectl zone install` on the board, which downloads the bundle from GitHub. Then
# `timectl zone <name>` sets the zone (or takes its new rule).

set -euo pipefail
cd "$(dirname "$0")/.."
target=${1:?usage: tools/tz-install.sh root@<host>}
# The name ssh will log in with: the one given, or the one its config picks for the host.
login=$(ssh -G "$target" 2>/dev/null | awk '$1 == "user" { print $2; exit }')
if [[ $login != root ]]; then
    echo "tz-install: the bundle goes to /sys/tz through /var/conf, which only root may write." >&2
    echo "Log in as root: tools/tz-install.sh root@${target#*@}" >&2
    echo "(the board must trust your key for root: 'key add root <key>' on its console)" >&2
    exit 2
fi
host=${target#*@}
tools/tz-bundle.sh --check
# Written beside it and renamed into place; the rm and mkdir lines may fail (nothing there yet).
if ! sftp -b - "root@$host" <<'SFTP'
-mkdir /var
-mkdir /var/conf
put tz/zones.bundle /var/conf/zones.bundle.part
-rm /var/conf/zones.bundle
rename /var/conf/zones.bundle.part /var/conf/zones.bundle
SFTP
then
    echo "tz-install: couldn't put the bundle in /var/conf on $host" >&2
    exit 1
fi
echo "put tzdata $(cat tz/VERSION) in /var/conf/zones.bundle on $host; installing it:"
exec tools/board/rootrun.py "root@$host" \
    "timectl zone install --from /var/conf/zones.bundle" \
    "timectl zone install: tzdata $(cat tz/VERSION), [0-9]+ zones, in /sys/tz/zones.bundle"
