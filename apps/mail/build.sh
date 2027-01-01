#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <file>: the mail program, with the libraries that sdk/tools/libc.sh and screen-so.sh have built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <file>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# The heap, 640 KB: a draft of 256 KB and its message take 628 KB (send.c), a list of 2,000 messages 556 KB, a message's text what is left.
# Also in link.opts, and what a board makes of it in the tests (mem).
mapfile -t screen < <("$sos/sdk/view/files.sh")
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -heap-size=655360 "-I$sos/src" "-I$sos/sdk/view" "-I$sos/apps/mail" \
    "$sos"/apps/mail/{mail,conn,account,send,settings,store,sync,index,box,folders,render,drafts,compose,reader}.c \
    "$sos"/apps/mail/proto/{summary,index,header,maildir,session,imap_parse,imap_cmd,folder,folderlist,limit,mutf7,draft,message,smtp,smtp_reply,starttls,reply,reply_mark}.c \
    "$sos"/apps/mail/proto/mime_{enc,hdr,qp,b64,cs,text,parse,html}.c "$sos"/src/time/{timeconv,tzrule}.c "$sos"/src/{files/path,shell/termtext}.c "${screen[@]}" -o "$3"
python3 -I "$sos/sdk/tools/apart.py" "$3" > /dev/null
