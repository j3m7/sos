#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Install the manual pages of this checkout (man/*.txt) on a board's SD card from this machine:
# tools/man-install.sh root@<host>. It needs root, because /var/conf and /sys are root's by owner and
# mode (docs/design/permissions.md §5), and the install is root's: the board must trust your SSH key for root (`key add
# root <key>` on its console, or as root). It
#
#   1. builds their archive and puts it in /var/conf/man.tgz over SFTP, written beside it and renamed into place,
#      so a copy cut short leaves no half archive;
#   2. has root run `man install --from /var/conf/man.tgz` and then `rm /var/conf/man.tgz`, over one
#      `ssh -T` session, each line after the previous one has ended;
#   3. checks that the board said the pages were installed, and exits non-zero if not.
#
# /var/conf is root's alone (owner and mode), so there is no hash to check. With any other
# login it says that root is needed and stops before it touches the board. The other way is
# `man install` on the board, which downloads the archive from GitHub: the pages as of the last
# release or later, which can be older than these.

set -euo pipefail
cd "$(dirname "$0")/.."
target=${1:?usage: tools/man-install.sh root@<host>}
# The name ssh will log in with: the one given, or the one its config picks for the host.
# A failing `ssh -G` (no ssh, a name it can't read) says so and stops: it is not "another login".
if ! sshcfg=$(ssh -G "$target" 2>&1); then
    echo "man-install: ssh -G $target failed: $sshcfg" >&2
    exit 2
fi
login=$(awk '$1 == "user" { print $2; exit }' <<<"$sshcfg")
if [[ $login != root ]]; then
    echo "man-install: the pages go to /sys/man through /var/conf, which are root's: only root may install them." >&2
    echo "Log in as root: tools/man-install.sh root@${target#*@}" >&2
    echo "(the board must trust your key for root: 'key add root <key>' on its console)" >&2
    exit 2
fi
host=${target#*@}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tools/man-bundle.sh --out "$tmp/man.tgz" || {
    echo "man-install: couldn't build the pages' archive (above)" >&2
    exit 1
}
# What a failure leaves in /var/conf, taken away again (best effort: the connection may be what
# failed; the lines with a `-` go on past an error).
cleanup() {
    sftp -b - "root@$host" >/dev/null 2>&1 <<'SFTP' || true
-rm /var/conf/man.tgz.part
-rm /var/conf/man.tgz
SFTP
}
# Written beside it and renamed into place, so a copy cut short leaves no half archive under the
# real name; the rm and mkdir lines may fail (nothing there yet).
if ! sftp -b - "root@$host" <<SFTP
-mkdir /var
-mkdir /var/conf
put "$tmp/man.tgz" /var/conf/man.tgz.part
-rm /var/conf/man.tgz
rename /var/conf/man.tgz.part /var/conf/man.tgz
SFTP
then
    echo "man-install: couldn't put the archive in /var/conf on $host" >&2
    cleanup                                 # a `.part` the put left, or the old archive's gap
    exit 1
fi
# The install, then the copy removed: `man install --from` keeps the file, and a copy left there
# would be installed again by the next --from of the same name. Its own rm line does that; if the
# second connection never got to run it (a login that failed), the copy is removed from here.
status=0
tools/board/rootrun.py "root@$host" \
    "man install --from /var/conf/man.tgz" 'man install: [0-9]+ pages? installed in /sys/man' \
    "rm /var/conf/man.tgz" "" || status=$?
if [[ $status -ne 0 ]]; then
    cleanup
fi
exit "$status"
