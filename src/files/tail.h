// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `tail [-f] [<n>] <file>...` (#715, #986, docs/design/jobs.md §4.2): each file's last n lines
// (10 by default), read from its last TAIL_FILE_READ bytes only, as `| tail` keeps (pipe.h's
// TAIL_MAX); with several files, each after a `==> <file> <==` header (GNU tail's), and a file
// that can't be read is reported and the rest shown (the job then fails). With -f (one file
// only), then what is added to it, polled every TAIL_POLL_US until Ctrl-C.
//
// -f never holds the file open between polls: each poll stats it, and opens, reads the new bytes
// and closes it within one step. The layer's open-file table refuses a writer while a reader has
// the file open (the log writer's readers stand aside, but any other writer's don't; under FatFs
// the log writer was refused too, #493), so following a file must not keep it. A file that shrinks
// was truncated or rotated: `tail: <file>: truncated` and it starts again from the beginning. A
// file that's gone, or a card that changed, ends it. A file another writer holds open (FS_BUSY: a
// Lua script's held file) is tried at the next poll. A poll's read never spans steps, so a rotation
// of a log file in /sys/log (the file layer's rule) never revokes it: the poll after it says the
// file is gone or truncated, as for any other file.

#ifndef SOS_TAIL_H
#define SOS_TAIL_H

#include "shell/shell.h"

#define TAIL_FILE_READ  4096        // the most of the file's end `tail <file>` reads
#define TAIL_POLL_US    500000      // -f: how often the file is looked at
#define TAIL_CHUNK      4096        // -f: the most read at a poll (more comes at the next step)

extern const shell_cmd_t tail_commands[];

#endif
