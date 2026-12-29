#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <file>: the mail program, with the library that sdk/tools/libc.sh has built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <file>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# The most it needs is one sync_t (sync.h) beside the reader's box_t (box.h), and the C library's own; the rest is static.
mapfile -t views < <("$sos/sdk/view/files.sh")
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -heap-size=2400000 "${views[@]}" "-I$sos/apps/mail" \
    "$sos"/apps/mail/{pmail,conn,account,send,settings,store,sync,index,box,folders,render,drafts,compose,reader}.c \
    "$sos"/src/mail/{summary,index,header,maildir,session,imap_parse,imap_cmd,folder,folderlist,limit,mutf7,draft,message,smtp,smtp_reply,starttls,reply,reply_mark}.c \
    "$sos"/src/mail/mime_{enc,hdr,qp,b64,cs,text,parse,html}.c "$sos"/src/time/{timeconv,tzrule}.c "$sos/src/files/path.c" -o "$3"
python3 -I "$sos/sdk/tools/apart.py" "$3" > /dev/null
