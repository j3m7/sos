// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEMPORARY: deleted by #1198, once no code words a FatFs result any more.
//
// The FRESULT FatFs would have given for a layer result, for code that is still on FatFs while
// the helpers it calls have moved onto the layer (docs/design/ext4.md §8, phase 2; decision 22):
// such code keeps wording results through files_error() and files_error_at(), whose words then
// stay the same. Each code goes back to the FRESULT the FatFs backend (fs_fat.c) made it from.
// The causes FR_DENIED hid come back as FR_DENIED, and files_error_at() looks again for its
// words, as it did.
//
// Two functions, because FS_NOSPC comes from two FRESULTs: a write that came up short is
// FILES_FULL (fs_to_fresult()), and a call that makes, removes or renames a name never writes
// short, so there it was FR_DENIED (fs_name_to_fresult()).

#ifndef SOS_FS_FS_FRESULT_H
#define SOS_FS_FS_FRESULT_H

#include "ff.h"

#include "files/fresult.h"
#include "fs/fs.h"

// A result of a call that reads or writes a file's contents (fs_read(), fs_write(), fs_seek(),
// fs_sync(), fs_close()): FS_NOSPC is FILES_FULL, "the card is full".
//
// Where one code stands for several FRESULTs, it goes back to the commonest: FS_NOCARD to
// FR_NOT_READY (also FR_NOT_ENABLED, FR_NO_FILESYSTEM and FR_INVALID_DRIVE, whose FatFs texts
// files_error() would have shown), FS_INVAL and FS_NAMETOOLONG to FR_INVALID_NAME (also
// FR_INVALID_PARAMETER, which no caller words), and FS_ACCES to FR_DENIED (also
// FR_WRITE_PROTECTED, which SOS's card driver never reports: no STA_PROTECT is set in lib/sdcard).
// FS_NOTDIR, which the FatFs backend never gives, is FR_NO_PATH, as FatFs says it.
static inline FRESULT fs_to_fresult(fs_err_t err) {
    switch (err) {
    case FS_OK:          return FR_OK;
    case FS_NOENT:       return FR_NO_FILE;
    case FS_NOPATH:      return FR_NO_PATH;
    case FS_NOTDIR:      return FR_NO_PATH;
    case FS_EXIST:       return FR_EXIST;
    case FS_ACCES:
    case FS_ISDIR:
    case FS_NOTEMPTY:    return FR_DENIED;
    case FS_NOSPC:       return FILES_FULL;
    case FS_BUSY:        return FR_LOCKED;
    case FS_NFILE:       return FR_TOO_MANY_OPEN_FILES;
    case FS_NAMETOOLONG:
    case FS_INVAL:       return FR_INVALID_NAME;
    case FS_IO:          return FR_DISK_ERR;
    case FS_CORRUPT:     return FR_INT_ERR;
    case FS_NOMEM:       return FR_NOT_ENOUGH_CORE;
    case FS_NOCARD:      return FR_NOT_READY;
    case FS_STALE:       return FR_INVALID_OBJECT;
    case FS_REVOKED:     return FILES_ROTATED;
    }
    return FR_INT_ERR;
}

// A result of fs_mkdir(), fs_remove(), fs_rename() or an open that creates: FS_NOSPC is the
// FR_DENIED FatFs gave for a full card or a directory that can't take another entry, which
// files_error_at() tells apart by a look at the card, and files_error() words as "denied".
static inline FRESULT fs_name_to_fresult(fs_err_t err) {
    return err == FS_NOSPC ? FR_DENIED : fs_to_fresult(err);
}

#endif
