// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log files' card side (core/logfile.h's hooks that touch the card): append, rotate, the
// time of the last rotation, and whether the last failure was only for a while. Through the file
// layer (src/fs) as FS_SYSTEM, so tests/test_logfile_fat.c runs it with the writer over the
// layer's FatFs backend on real FatFs (FF_FS_LOCK as on the board), wrapped as in the firmware.

#ifndef SOS_LOGFILE_FAT_H
#define SOS_LOGFILE_FAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool logfile_fat_append(const char *path, const char *data, size_t n, const char **why);
bool logfile_fat_rotate_file(const char *path, const char **why);
bool logfile_fat_load_rotated(int64_t *unix_s);
bool logfile_fat_save_rotated(int64_t unix_s, const char **why);

// The last failure was temporary: memory short (#194), the file in use by a reader (FR_LOCKED:
// an SFTP get, the pager), no lock entry free (FR_TOO_MANY_OPEN_FILES) or the card full
// (FR_DENIED). Each goes away without a mount, so the writer tries again by itself (#493).
bool logfile_fat_temporary(void);

#endif
