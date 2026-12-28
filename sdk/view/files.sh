#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# files.sh: the source files a program with view.h is built with, and their directory for the compiler, one a line.
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
printf '%s\n' "-I$sos/src" "-I$sos/sdk/view" '-DPROMPT_STOP_KEY="Ctrl-G"' "$sos/sdk/view/view.c" "$sos"/src/edit/{screen,prompt,list,pager,editor}.c \
    "$sos"/src/shell/{charwidth,termtext,keys}.c
