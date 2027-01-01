#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# files.sh: what a program that uses libscreen.h has among its arguments for tools/cc.sh, behind its own files, one a line: the
# header's directory and the library that tools/screen-so.sh has built, or with SOS_SHARED= the archive to have it built in.
# files.sh --sources: the library's own sources and options, for screen-so.sh.
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
if [[ ${1-} == --sources ]]; then
    printf '%s\n' "-I$sos/src" "-I$sos/sdk/view" -DPROMPT_IN_PROGRAM -DLINEEDIT_MAX=1024 "$sos"/sdk/view/{ui,view,line}.c \
        "$sos"/src/edit/{screen,prompt,list,pager,editor}.c "$sos"/src/shell/{charwidth,termtext,keys,lineedit}.c
    exit
fi
# shellcheck source=sdk/tools/shared-default.sh
. "$sos/sdk/tools/shared-default.sh"
library=libscreen.so.1
[[ $SOS_SHARED ]] || library=libscreen.a
printf '%s\n' "-I$sos/sdk/view" "$sos/sdk/out/$library"
