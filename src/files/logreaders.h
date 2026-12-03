// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Readers of the log files hold no FatFs lock slot (files/logreaders.c).
//
// With FF_FS_LOCK, a file open for reading can't be opened for writing: the log writer's append
// failed (FR_LOCKED) while any command, SFTP client or Lua script had a log file open, and every
// file waited. A read-only f_open() of a file in /sys/log (path_is_in_log_dir()) now gives its
// lock slot back at once and is recorded here instead, so the writer appends while it reads.
// What would free or rewrite the file's clusters (f_unlink(), f_rename(), f_truncate(), an open
// for writing other than an append) revokes its readers first and goes ahead: their next
// f_read(), f_lseek() or f_gets() fails with FILES_ROTATED. f_close() takes the record away.
// Linked with -Wl,--wrap= for f_open, f_unlink, f_rename, f_truncate, f_read, f_lseek and
// f_gets, and f_close's wrap (files/fclose_wrap.c, which calls logreaders_close()).

#ifndef SOS_LOGREADERS_H
#define SOS_LOGREADERS_H

#include <stdbool.h>

#include "ff.h"

// Readers recorded at most; one more is refused (FR_TOO_MANY_OPEN_FILES), never given a slot.
#define LOGREADERS_MAX 8

// For f_close()'s wrap: true if `fp` was a recorded reader, now closed (record gone, FIL
// invalid); false if it holds a lock slot as usual.
bool logreaders_close(FIL *fp);

// Readers recorded on the mounted volume and not revoked (tests).
int logreaders_count(void);

// True if `fp` is a reader whose file was rotated, removed or rewritten since it was opened.
bool logreaders_rotated(const FIL *fp);

#endif
