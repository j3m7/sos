#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <file>: the IRC client, with the library that sdk/tools/libc.sh has built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <file>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# The heap: only what the C library takes; all else is static. Also in link.opts.
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -heap-size=16384 "-I$sos/src" "-I$sos/sdk/view" '-DPROMPT_STOP_KEY="Ctrl-G"' -DLINEEDIT_MAX=510 "$sos"/apps/irc/{irc,setup,irc_conf,irc_view,irc_client,irc_session,irc_msg}.c \
    "$sos/sdk/view/view.c" "$sos"/src/edit/{screen,prompt,list}.c "$sos"/src/shell/{lineedit,keys,termtext,charwidth}.c -o "$3"
python3 -I "$sos/sdk/tools/apart.py" "$3" > /dev/null
