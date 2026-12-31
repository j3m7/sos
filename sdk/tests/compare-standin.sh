#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# compare-standin.sh <kit> <compiler's directory> <name> <name> [<step or option>...]: compare-board.py without a board, to find the
# script's own faults. `ssh` and `sftp` are stand-ins (compare-standin/): bash in a temporary directory, with SOS's rules for `&`.
# Programs run in the emulator (tools/run.py, by the firmware's loader; PYTHON has `unicorn`); the hostile ones and the screens are
# acted, and so are the mail account and the chat, of which nothing leaves this PC. The compiler is for the board's `cc`. It says
# nothing about the board.
# To see what the script makes of a fault: SPOIL=<program> makes that one's output wrong; GONE=<text>: after the first line with it
# the board doesn't answer any more; NO_QUESTION=1: `secret add` doesn't ask; NO_CHAT=1: the chat's server refuses.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
kit=$(cd "${1:?usage: compare-standin.sh <kit> <compiler\'s directory> <name> <name> [<step>...]}" && pwd)
tcc=$(cd "$2" && pwd)
shift 2
"$here/../tools/libc.sh" "$tcc" > /dev/null         # for `cc`
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work"/{bin,ps,home/somebody,home/root,var/bin,var/mail}
echo installed > "$work/var/bin/cc"
ln -s "$here/compare-standin/ssh.py" "$work/bin/ssh"
ln -s "$here/compare-standin/ssh.py" "$work/bin/sftp"
printf 'MAIL_TEST_HOST=mail.example\nMAIL_TEST_USER=nobody@mail.example\nMAIL_TEST_APP_PASSWORD=wxyz qjkv zzqx vvkj\n' > "$work/mail.env"
chmod 600 "$work/mail.env"                         # a made-up account
status=0
STANDIN=$work STANDIN_TCC=$tcc PATH="$work/bin:$PATH" python3 "$here/compare-board.py" --who nobody --user somebody --kit "$kit" \
    --login "$work/mail.env" --login-folder tests --chat irc.example "$@" || status=$?
left=$(cd "$work" && find home var/mail ps -mindepth 2 ! -name .bash_history | head)
[ ! -e "$work/secret" ] || left="$left the secret"
[ -z "$left" ] || { echo "left behind: $left"; status=1; }
exit "$status"
