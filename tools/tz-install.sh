#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Install the time zone bundle (tz/zones.bundle) on a board's SD card from this machine:
# tools/tz-install.sh root@<host>. It needs root, because /var/conf and /sys are root's by owner and
# mode (docs/design/permissions.md §5), and the install is root's: the board must trust your SSH key for root (`key add
# root <key>` on its console, or as root). It
#
#   1. puts the bundle in /var/conf/zones.bundle over SFTP, written beside it and renamed into
#      place, so a copy cut short leaves no half bundle;
#   2. has root run `timectl zone install --from /var/conf/zones.bundle` over one `ssh -T` session
#      (the board checks the bundle, puts it in /sys/tz/zones.bundle and removes the /var/conf
#      file once it is in place; after a failure the file stays, and the next run replaces it; if the
#      install could not be run at all (the second login failed), the file is removed again);
#   3. checks that the board said the bundle was installed, and exits non-zero if not.
#
# /var/conf is root's alone (owner and mode), so there is no hash to check. With any other
# login it says that root is needed and stops before it touches the board. The other way is
# `timectl zone install` on the board, which downloads the bundle from GitHub. Then
# `timectl zone <name>` sets the zone (or takes its new rule).

set -euo pipefail
cd "$(dirname "$0")/.."
target=${1:?usage: tools/tz-install.sh root@<host>}
# The name ssh will log in with: the one given, or the one its config picks for the host.
# A failing `ssh -G` (no ssh, a name it can't read) says so and stops: it is not "another login".
if ! sshcfg=$(ssh -G "$target" 2>&1); then
    echo "tz-install: ssh -G $target failed: $sshcfg" >&2
    exit 2
fi
login=$(awk '$1 == "user" { print $2; exit }' <<<"$sshcfg")
if [[ $login != root ]]; then
    echo "tz-install: the bundle goes to /sys/tz through /var/conf, which are root's: only root may install them." >&2
    echo "Log in as root: tools/tz-install.sh root@${target#*@}" >&2
    echo "(the board must trust your key for root: 'key add root <key>' on its console)" >&2
    exit 2
fi
host=${target#*@}
tools/tz-bundle.sh --check
# What a failure leaves in /var/conf, taken away again (best effort: the connection may be what
# failed; the lines with a `-` go on past an error). The bundle itself stays after a failed
# install (see above), but not when the install was never run.
cleanup() {
    sftp -b - "root@$host" >/dev/null 2>&1 <<'SFTP' || true
-rm /var/conf/zones.bundle.part
SFTP
}
cleanup_all() {
    sftp -b - "root@$host" >/dev/null 2>&1 <<'SFTP' || true
-rm /var/conf/zones.bundle.part
-rm /var/conf/zones.bundle
SFTP
}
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
    cleanup                                 # a `.part` the put left
    exit 1
fi
echo "put tzdata $(cat tz/VERSION) in /var/conf/zones.bundle on $host; installing it:"
status=0
tools/board/rootrun.py "root@$host" \
    "timectl zone install --from /var/conf/zones.bundle" \
    "timectl zone install: tzdata $(cat tz/VERSION), [0-9]+ zones, in /sys/tz/zones.bundle" ||
    status=$?
if [[ $status -eq 2 ]]; then                # rootrun never got to run it (the login failed)
    cleanup_all
fi
exit "$status"
