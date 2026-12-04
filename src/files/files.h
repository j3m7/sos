// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File commands on the SD card (ls, cd, pwd, cat, cp, mv, rm, mkdir, echo). Long ones run as
// shell jobs, a bounded amount of work per main-loop pass.

#ifndef SOS_FILES_H
#define SOS_FILES_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"

#include "files/fresult.h"

#include "shell/shell.h"

// The file commands, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t files_commands[];
void files_help(shell_t *sh);

// `cat <file>` as a job, for commands that print a file as plain text when their output is piped
// (`more <file> | tail 5`). `arg` is the file as the user typed it (relative to the shell's
// directory); messages start with `who` (the calling command's name).
void files_cat(shell_t *sh, const char *who, const char *arg);

// The card a job works on (#446). After a card is pulled and one is put back (another, or the
// same again), a path names a file on the card mounted then: work that carries a path from one
// main-loop pass to the next (a .part deleted at the end, a file opened late, a directory opened
// again, a save) must not act on it. A job takes files_card() once it has mounted the card, and
// asks files_card_changed() before every step that uses a path again; on true it stops and says
// FILES_CARD_CHANGED. (FatFs itself refuses the old card's open files and directories.) Steps
// within one pass need no check: the card can't change under a running call.
typedef uint32_t files_card_t;
files_card_t files_card(void);                  // the mounted card now (sdcard_generation())
bool files_card_changed(files_card_t card);     // unmounted, or mounted again, since `card`
#define FILES_CARD_CHANGED "the card changed"

// A file command or an SFTP transfer holds open files (formatting or unmounting would break it).
// files_hold() returns the hold, to give back with files_release(). A hold counts only for the card
// it was taken on: a hold from an older generation (a card since pulled and mounted again) no
// longer counts, so a holder forgotten on the old card (an idle SFTP handle, the pager) doesn't
// keep `sd format`, `sd check` or `sd unmount` refusing; its files are gone with that mount. Nor
// does any hold while no card is mounted (a card that dropped, before the next mount).
// The hold is the card it was taken on (files_card()), so a job that holds the files layer from
// its start can ask files_card_changed(hold).
typedef files_card_t files_hold_t;
bool files_busy(void);
files_hold_t files_hold(void);  // one more holder of open files
void files_release(files_hold_t hold);

// The single place deciding whether a path on the card may be changed: called with the
// absolute path before every write, create, delete, rename (both names), mkdir and attribute
// change, by the shell file commands (`sh`: the session's shell) and SFTP (`sh` NULL). /sys, /var
// itself and /var/conf (path_is_protected()) may only be changed from an admin shell (the
// console).
bool files_write_allowed(const shell_t *sh, const char *path);

// FatFs writes a file's directory entry (its size and date) only at f_sync() or f_close(), so
// until then `ls` sees a new file at size 0 and date zero, and a reset loses what was written
// (#218). Whoever writes a file for a while (tee and `>`, cp, SFTP uploads) calls this after each
// write that wrote something, with `*synced_at` set to time_us_64() at the open: it syncs the file
// when `*synced_at` (the open, or the last sync) is a second old, and then sets it to now. When no
// sync is due it costs one clock read and a compare, so a fast writer is unaffected; a sync costs
// a directory-sector write and a partial data-sector rewrite, at most one a second per file.
// Returns f_sync()'s result, or FR_OK when no sync was due.
FRESULT files_sync_if_due(FIL *f, uint64_t *synced_at);

// Is the file `fi` describes (from f_stat() or f_readdir()) being written: made and not yet
// synced, so that its directory entry has no date yet? `ls` shows it as "being written"; `tar c`
// skips it. A file being written that has been synced has its date, but FatFs's lock refuses to
// open it a second time (FR_LOCKED) for as long as it is open for writing.
bool files_being_written(const FILINFO *fi);

// A finished `<dest>.part` (closed) put in place of `dest`: fetch's download, gunzip's output.
// Returns FILES_INSTALLED when `part` is `dest` now. On a failure *why says why (static text),
// and the result says what became of `part`:
// - FILES_NOT_INSTALLED: nothing on the card changed (an old `dest` is still there); the caller
//   deletes `part`. Refusals: `dest` is a directory, or exists and `replace` is false.
// - FILES_KEPT: `part` must not be deleted, and where things are has been printed (see .c).
// Messages start with `cmd`; `what` names the new file in them ("download", "output").
typedef enum {
    FILES_INSTALLED,
    FILES_NOT_INSTALLED,
    FILES_KEPT,
} files_install_t;
files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what,
                                   const char *part, const char *dest, bool replace,
                                   const char **why);

// Make every directory above `path` (absolute; "/sys/man/ls.txt" makes /sys and /sys/man), and
// with `self` true, `path` itself too. A directory that exists already is fine. Returns a FatFs
// result (FRESULT): FR_OK, or why one couldn't be made (FR_EXIST if a file is in the way).
// It doesn't check files_write_allowed(): callers that write for a person check first.
int files_make_dirs(const char *path, bool self);

// A short description of a FatFs result (FRESULT) or FILES_FULL, e.g. "no such file". For
// FR_DENIED, which has several causes, files_error_at() tells them apart where it can.
const char *files_error(int fr);

// FatFs's own text for a result (FRESULT_str()), or SOS's for FILES_FULL: for the messages that
// show FatFs's wording (`sd`). Only `sd format` calls FRESULT_str() itself, on f_mkfs()'s result,
// the one place FR_MKFS_ABORTED means what FatFs says.
const char *files_fr_str(int fr);

// What the FatFs call that gave a result was doing to `path`, for files_error_at().
typedef enum {
    FILES_DELETE,       // f_unlink(path)
    FILES_CREATE,       // f_open() for writing, f_mkdir(), or f_rename() onto path
} files_op_t;

// files_error(fr), but for FR_DENIED a look at `path` and the card says which cause it was:
// deleting, "read-only" or "directory not empty"; creating, "is a directory", "read-only", "the
// card is full" or "its directory can't take another entry" (both, when the card's free space
// isn't known and counting it would take a whole FAT32 FAT: never a long scan for a message).
// Core 0, the card mounted.
const char *files_error_at(int fr, files_op_t op, const char *path);

// "<cmd>: <part>: exists (move or remove it)", for a writer whose temporary name (files/
// partname.h) is already taken: someone's file, never written over. In pieces, so a long name
// isn't cut at shell_eprintf()'s 256 bytes.
void files_part_exists(shell_t *sh, const char *cmd, const char *part);

#endif
