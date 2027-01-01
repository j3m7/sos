#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# files.sh: what a program that uses libscreen.h has among its arguments for tools/cc.sh, one a line: the header's directory, and
# the library that tools/screen-so.sh has built. With SOS_SHARED= it is the library's sources.
# files.sh --sources: those in any case, for screen-so.sh.
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=sdk/tools/shared-default.sh
. "$sos/sdk/tools/shared-default.sh"
if [[ ${1-} != --sources && $SOS_SHARED ]]; then
    printf '%s\n' "-I$sos/sdk/view" "$sos/sdk/out/libscreen.so.1"
else
    printf '%s\n' "-I$sos/src" "-I$sos/sdk/view" -DPROMPT_IN_PROGRAM -DLINEEDIT_MAX=1024 "$sos"/sdk/view/{ui,view,line}.c \
        "$sos"/src/edit/{screen,prompt,list,pager,editor}.c "$sos"/src/shell/{charwidth,termtext,keys,lineedit}.c
fi
