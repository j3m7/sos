// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Readers never hold the log files off (fs/fat/logreaders.c).
//
// With FF_FS_LOCK, a file open for reading can't be opened for writing: the log writer's append
// failed (FR_LOCKED) while any command, SFTP client or Lua script had a log file open, and every
// file waited. Every read-only f_open() is now recorded with the file's directory entry. When
// the writer opens, removes, renames or cuts a file in /sys/log, the readers of that file (found
// by its entry, however they spelled it) give their lock slots back and read on; what would
// free or rewrite the file's clusters (f_unlink(), f_rename(), f_truncate(), an open for writing
// other than an append) revokes them too: their next f_read(), f_lseek() or f_gets() fails with
// FILES_ROTATED. f_close() takes the record away. Linked with -Wl,--wrap= for f_open, f_unlink,
// f_rename, f_truncate, f_read, f_lseek and f_gets, and f_close's wrap (fs/fat/fclose_wrap.c,
// which calls logreaders_close()).

#ifndef SOS_LOGREADERS_H
#define SOS_LOGREADERS_H

#include <stdbool.h>

#include "ff.h"

// Read-only opens recorded at most: FatFs's FF_FS_LOCK slots, and room for readers that gave
// theirs back. One more is refused (FR_TOO_MANY_OPEN_FILES), never left unrecorded.
#define LOGREADERS_MAX (FF_FS_LOCK + 8)

// For f_close()'s wrap: true if `fp` was a reader that gave its slot back, now closed (record
// gone, FIL invalid); false if FatFs closes it as usual (its record, if any, gone).
bool logreaders_close(FIL *fp);

// Readers recorded on the mounted volume and not revoked; of those, still holding a slot (tests).
int logreaders_count(void);
int logreaders_holding(void);

// True if `fp` is a reader whose file was rotated, removed or rewritten since it was opened.
bool logreaders_rotated(const FIL *fp);

// Where a file's directory entry is, the sector and the offset in it: what FatFs's lock and the
// records here know an open file by, however its path was spelled. For the file layer's FatFs
// backend (src/fs/fs_fat.c), whose open-file table keys files the same way. Of an open FIL; and of
// the file at `path`, found by opening it to read on this file's scratch FIL and closing it, as
// the writer's lookup does (FR_NO_FILE, FR_LOCKED while a writer has it open, ...: f_open()'s
// result). Core 0, as every FatFs call.
void logreaders_entry_of(const FIL *fp, LBA_t *sect, UINT *ofs);
FRESULT logreaders_entry_at(const TCHAR *path, LBA_t *sect, UINT *ofs);

#endif
