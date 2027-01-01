#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# files.sh: the source files a program with view.h is built with, and their directory for the compiler, one a line.
# files.sh --library: those of libscreen (libscreen.h), for tools/screen-so.sh, or for a program that has it built in.
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
printf '%s\n' "-I$sos/src" "-I$sos/sdk/view" -DPROMPT_IN_PROGRAM "$sos"/sdk/view/{view,page}.c "$sos"/src/edit/{screen,prompt,list,pager,editor}.c \
    "$sos"/src/shell/{charwidth,termtext,keys}.c
[[ ${1-} != --library ]] || printf '%s\n' -DLINEEDIT_MAX=1024 "$sos"/sdk/view/{ui,line}.c "$sos/src/shell/lineedit.c"
