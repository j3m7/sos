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
#include "files/holds.h"
#include "fs/fs.h"

#include "shell/shell.h"

// The file commands, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t files_commands[];
void files_help(shell_t *sh);

// `cat <file>` as a job, for commands that print a file as plain text when their output is piped
// (`more <file> | tail 5`). `arg` is the file as the user typed it (relative to the shell's
// directory); messages start with `who` (the calling command's name).
void files_cat(shell_t *sh, const char *who, const char *arg);

// A job's own copy of names (argv lives only as long as the command's line): one HEAP_FILES
// block, names[n] NULL, freed with heap_release(HEAP_FILES, ...). NULL when out of memory.
char **files_copy_names(int n, const char *const *names);

// The card a job works on and the holds on open files: files/holds.h.

// The single place deciding whether a path on the card may be changed: called with the
// absolute path before every write, create, delete, rename (both names), mkdir and attribute
// change, by the shell file commands (`sh`: the session's shell) and SFTP (`sh` NULL). /sys, /var
// itself and /var/conf (path_is_protected()) may only be changed from an admin shell (the
// console).
bool files_write_allowed(const shell_t *sh, const char *path);

// Who a shell is to the file layer (src/fs/fs.h): FS_CONSOLE for an admin shell (the console),
// FS_USER for any other and for no shell, so that the layer's write check refuses what
// files_write_allowed() refuses for the same shell.
const fs_cred_t *files_cred(const shell_t *sh);

// FatFs writes a file's directory entry (its size and date) only at f_sync() or f_close(), so
// until then `ls` sees a new file at size 0 and date zero, and a reset loses what was written
// (#218). Whoever writes a file for a while (tee and `>`, cp, SFTP uploads, tar, gzip) calls this
// after each write that wrote something, with `*synced_at` set to time_us_64() at the open: it
// syncs the file when `*synced_at` (the open, or the last sync) is a second old, and then sets
// it to now. When no sync is due it costs one clock read and a compare, so a fast writer is
// unaffected; a sync costs a directory-sector write and a partial data-sector rewrite, at most
// one a second per file.
// Returns f_sync()'s result, or FR_OK when no sync was due.
FRESULT files_sync_if_due(FIL *f, uint64_t *synced_at);
// The same for a handle of the file layer (src/fs/fs.h), as tee, `>` and cp write: fs_sync()'s
// result, or FS_OK when no sync was due. It takes files_sync_if_due()'s name once that has no
// FatFs caller left (tar and gzip, #1196).
fs_err_t files_sync_if_due_fs(fs_file_t *f, uint64_t *synced_at);

// Is the file `fi` describes (from f_stat() or f_readdir()) being written: made and not yet
// synced, so that its directory entry has no date yet? `ls` shows it as "being written"; `tar c`
// skips it. A file being written that has been synced has its date, but FatFs's lock refuses to
// open it a second time (FR_LOCKED) for as long as it is open for writing. `ls` reads the same
// from the layer's fs_stat_t (no date: mtime 0); this FILINFO form is tar's until it moves.
bool files_being_written(const FILINFO *fi);

// A finished `<dest>.part` (closed) put in place of `dest`: fetch's download, gunzip's output.
// Returns FILES_INSTALLED when `part` is `dest` now. On a failure *why says why (static text),
// and the result says what became of `part`:
// - FILES_NOT_INSTALLED: nothing on the card changed (an old `dest` is still there); the caller
//   deletes `part`. Refusals: `dest` is a directory, or exists and `replace` is false.
// - FILES_KEPT: `part` must not be deleted, and where things are has been printed (see .c).
// Messages start with `cmd`; `what` names the new file in them ("download", "output"). The names
// change through the file layer as `sh` (files_cred()); callers check files_write_allowed() for
// both names first, as they did.
typedef enum {
    FILES_INSTALLED,
    FILES_NOT_INSTALLED,
    FILES_KEPT,
} files_install_t;
files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what,
                                   const char *part, const char *dest, bool replace,
                                   const char **why);

// Make every directory above `path` (absolute; "/sys/man/ls.txt" makes /sys and /sys/man), and
// with `self` true, `path` itself too, through the file layer as `who`. A directory that exists
// already is fine, even where `who` may not change it. Returns FS_OK, or why one couldn't be
// made (FS_EXIST if a file is in the way, FS_ACCES if `who` may not make it). Code still on
// FatFs words the result through fs_name_to_fresult() (fs/fs_fresult.h).
// Callers that write for a person still check files_write_allowed() first, so their refusal
// says what it said; the layer's check applies inside too, with `who`.
fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self);

// A short description of a FatFs result (FRESULT) or FILES_FULL, e.g. "no such file". For
// FR_DENIED, which has several causes, files_error_at() tells them apart where it can.
const char *files_error(FRESULT fr);

// FatFs's own text for a result (FRESULT_str()), or SOS's for FILES_FULL: for the messages that
// show FatFs's wording (`sd`). Only `sd format` calls FRESULT_str() itself, on f_mkfs()'s result,
// the one place FR_MKFS_ABORTED means what FatFs says.
const char *files_fr_str(FRESULT fr);

// What the FatFs call that gave a result was doing to `path`, for files_error_at().
typedef enum {
    FILES_DELETE,       // f_unlink(path)
    FILES_CREATE,       // f_open() for writing, f_mkdir(), or f_rename() onto path
} files_op_t;

// files_error(fr), but for FR_DENIED a look at `path` and the card says which cause it was:
// deleting, "read-only" or "directory not empty"; creating, "is a directory", "read-only", "the
// card is full" or "its directory can't take another entry" (both, when the card's free space
// isn't known and counting it would read more than FREECOUNT_CHEAP_SECTORS: never a long scan
// for a message).
// Core 0, the card mounted.
const char *files_error_at(FRESULT fr, files_op_t op, const char *path);

// A line of pieces (strings, then NULL), with a newline added: to the messages (err) or the
// output. In pieces, so a long name isn't cut at shell_printf()'s 256 bytes (#884); a line
// that carries a name or a typed word goes this way. `err` is an int, not a bool: the parameter
// before `...` must not be one that default promotion changes (va_start, C17 7.16.1.4; #1129).
void files_say(shell_t *sh, int err, ...) __attribute__((sentinel));

// "<cmd>: <part>: exists (move or remove it)", for a writer whose temporary name (files/
// partname.h) is already taken: someone's file, never written over. In pieces, so a long name
// isn't cut at shell_eprintf()'s 256 bytes.
void files_part_exists(shell_t *sh, const char *cmd, const char *part);

#endif
