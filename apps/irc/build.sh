#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <file>: the IRC client, with the libraries that sdk/tools/libc.sh and screen-so.sh have built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <file>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# The heap: what the C library and the screen take; all else is static. Also in link.opts.
mapfile -t screen < <("$sos/sdk/view/files.sh")
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -heap-size=24576 "-I$sos/src" "-I$sos/sdk/view" "$sos"/apps/irc/{irc,setup,irc_conf,irc_view,irc_client,irc_session,irc_msg}.c \
    "$sos/src/shell/termtext.c" "${screen[@]}" -o "$3"
python3 -I "$sos/sdk/tools/apart.py" "$3" > /dev/null
