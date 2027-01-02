// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File commands on the SD card (ls, cd, pwd, cat, cp, mv, rm, mkdir, echo). Long ones run as
// shell jobs, a bounded amount of work per main-loop pass.

#ifndef SOS_FILES_H
#define SOS_FILES_H

#include <stdbool.h>
#include <stdint.h>

#include "files/holds.h"
#include "files/samepath.h"          // files_not_made()
#include "fs/fs.h"

#include "shell/shell.h"

// The file commands, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t files_commands[];
void files_help(shell_t *sh);

// `cat <file>` as a job, for commands that print a file as plain text when their output is piped
// (`more <file> | tail 5`). `arg` is the file as the user typed it (relative to the shell's
// directory); messages start with `who` (the calling command's name).
void files_cat(shell_t *sh, const char *who, const char *arg);

// An option word `cmd` can't take (options.h: `why`), then its usage: the command has failed.
void files_bad_option(shell_t *sh, const char *cmd, const char *why, const char *usage);

// A job's own copy of names (argv lives only as long as the command's line): one HEAP_FILES
// block, names[n] NULL, freed with heap_release(HEAP_FILES, ...). NULL when out of memory.
char **files_copy_names(int n, const char *const *names);

// The card a job works on and the holds on open files: files/holds.h.

// The record of a root shell's change to a protected path (/sys, /var itself and /var/conf,
// path_is_protected()), for the commands that go on to change `path` (users.md §8.4): the log gets
// a line, as SFTP's changes there are recorded (docs/design/permissions.md §7: a list of what to
// record, no longer a rule; whether the change is allowed is the file layer's own test of owners
// and modes). The record states the intent: the change may still be refused. Once per command
// line: the first path, then "more" once if the line goes on to others. Only a shell with root's
// credential gets one: an ordinary user's, cron's and Lua's writes (sh NULL) log nothing; the
// firmware's own writers (FS_SYSTEM: the log files, config saves) do not come here.
void files_note_change(shell_t *sh, const char *path);

// A root shell that is about to run or install the file at `path` (resolved) says so on its error
// stream when the file isn't root's, or has the write bit for group or others: what it holds is
// then not only root's to say (permissions.md §7 keeps no path rule, and doesn't refuse). One
// line, `cmd: warning: ...`; nothing for another shell, a file that isn't there (the command
// says that) or a stat that fails. True: it was said.
bool files_warn_untrusted(shell_t *sh, const char *cmd, const char *path);

// The same test without a shell, for a scheduled entry (docs/design/permissions.md §8.1): NULL, or
// why the file at `path` (resolved), or a directory on the way to it, can be changed by someone who isn't `owner`
// or root (and in `at`, unless NULL, which of them: "" if none can be named): a file that isn't theirs, or that group or others can write, or a directory that isn't
// theirs and isn't sticky when others can write it, or a directory whose path is over 255 bytes,
// which isn't looked at. One that isn't there is asked for its directories, a sticky one too: someone else might put it
// there. `who` is the credential that looks. `owner` 0 is root's alone, as the warning above.
const char *files_untrusted_why(const fs_cred_t *who, uint16_t owner, const char *path, char *at, size_t at_size);

// Who a shell is to the file layer (src/fs/fs.h, docs/design/users.md §7): its user's credential,
// FS_ROOT for root, on any channel (shell_user_is_root()), FS_USER ("nobody")
// for no shell. (A script's is its starter's: program_uid().) A fixed record: the pointer stays good for
// as long as the board runs, so a job may keep it after its shell is gone.
const fs_cred_t *files_cred(const shell_t *sh);

// The same for a user who has no shell: SFTP's session. A uid the
// fixed table of credentials has no room for gets FS_USER, never another user's.
const fs_cred_t *files_cred_of(uint16_t uid);

// The record of uid's own, made if there is room for it: NULL when the table is full and has none
// for this uid (files_cred_of() gives FS_USER then). What an SSH login asks, so that a user
// without a record of their own is refused and never works as "nobody".
const fs_cred_t *files_cred_own(uint16_t uid);

// `user del` (docs/design/permissions.md §8): uid's record, if it has one, becomes "nobody"'s
// (uid 65534, no flag), so a job or script still holding it goes on as nobody, never as the
// removed user; from now on files_cred_own(uid) is NULL and files_cred_of(uid) FS_USER. Root and
// "nobody" have no record here: nothing happens for them.
void files_cred_removed(uint16_t uid);

// A group changed, or a user left every group (`group add|del|join|leave`, `user del`,
// docs/design/groups.md §3.1): every record's groups are read again, in place, so a shell's or a
// session's credential tests the new groups at its next check. Root's, "nobody"'s and the
// system's have none. A copy taken by value (a stage) keeps its own.
void files_cred_groups_changed(void);

// The gids of the groups `uid` is in (not its own gid), into `gids` (room for FS_CRED_GROUPS_MAX):
// how many. modes.c's, from the configuration; files.c's own, weak, says none, for a build without
// modes.c (the host tests that don't link it).
unsigned files_user_groups(uint16_t uid, uint16_t *gids);

// Where a user's shell and SFTP session start, and `cd` alone goes (docs/design/permissions.md
// §5): /home/<name>, or /root for root (whatever `name` is), when it is a directory of theirs the
// user's credential can reach, else "/" (no card, a card that isn't adopted, no home yet). Into
// `out` (`cap` bytes).
void files_home_dir(uint16_t uid, const char *name, char *out, size_t cap);

// The name of the user with `uid` for `ls -l` ("root" for 0), or NULL if none has it: the users
// table's (modes.c). files.c's own, weak, says NULL, for a build without modes.c (the host tests
// that don't link it): then every owner shows as its number.
const char *files_user_name(uint16_t uid);

// The uid of the user called `name` ("root" is 0), or -1 if there is none: the same table, the
// other way. The same weak default (-1) in files.c.
int files_user_uid(const char *name);

// The same for a gid, for `ls -l`'s group column and chown's group: a user's own group has their
// name, a group its own (docs/design/groups.md §3); 65534 is "nobody". NULL / -1 if none has it.
// The weak defaults in files.c say NULL and -1.
const char *files_group_name(uint16_t gid);
int files_group_gid(const char *name);

// Until a sync, what a writer wrote is only promised to reach the card within the backend's limits
// (fs.h, fs_sync()), so a reset can lose it (#218; under FatFs `ls` also saw a new file at size 0
// and date zero until then). Whoever writes a file for a while (tee and `>`, cp, SFTP uploads, tar,
// gzip) calls this after each write that wrote something, with `*synced_at` set to time_us_64() at
// the open: it syncs the file when `*synced_at` (the open, or the last sync) is a second old, and
// then sets it to now. When no sync is due it costs one clock read and a compare, so a fast writer
// is unaffected; a sync writes what is pending to the card, at most one a second per file.
// Returns fs_sync()'s result, or FS_OK when no sync was due.
fs_err_t files_sync_if_due(fs_file_t *f, uint64_t *synced_at);

// A new temporary file at `path`, opened to write, private (FS_O_EXCL | FS_O_PRIVATE: one that
// is there is FS_EXIST), and its identity in *made, by which the calls below know it.
fs_err_t files_open_new(fs_file_t *f, const fs_cred_t *who, const char *path, fs_id_t *made);
// Removes `path` while it is the file `made`, or says for `cmd` that it is left and why, or that
// it is gone, and returns false.
bool files_remove_made(shell_t *sh, const char *cmd, const fs_cred_t *who, const char *path,
                       const fs_id_t *made);

// A finished `<dest>.part` (closed) put in place of `dest` by one rename: fetch's download,
// gunzip's output. With `replace` a file at `dest` is replaced in the same step, so the name has
// the old file or the new one whenever the power goes (FS_RENAME_REPLACE, fs.h).
// Returns FILES_INSTALLED when `part` is `dest` now. On a failure *why says why (static text),
// and the result says what becomes of `part`:
// - FILES_NOT_INSTALLED: the caller deletes `part` (files_remove_made()); what was at `dest` is
//   still there. `dest` is a directory, or exists and `replace` is false, or nothing is there and
//   the rename failed, or `part` is no longer the file `made` (nothing is changed then).
// - FILES_KEPT: with `replace`, the old file at `dest` couldn't be replaced, whatever the reason
//   (it is open, it isn't the caller's to replace, the card is full or failed), and is still
//   there. `part` must not be deleted; why and where it is have been printed.
// `made` is the identity files_open_new() gave for `part`. Before the rename `part` takes what it keeps of the old file (fs_take_mode(), which asks the
// file at `dest`): its mode, and for root its owner and group; a new name gets `fresh` under the
// mask (FS_MODE_FILE, or a copy's source's). The rename is made only when that was read and
// given; a failure there is answered as the rename's. A reset between the two leaves the old
// file under its name, and the whole `part` with that mode (and owner) beside it.
// Messages start with `cmd`; `what` names the new file in them ("download", "output"). The name
// changes through the file layer as `sh` (files_cred()); the layer's test of owner and
// mode applies to both names.
typedef enum {
    FILES_INSTALLED,
    FILES_NOT_INSTALLED,
    FILES_KEPT,
} files_install_t;
files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what,
                                   const char *part, const fs_id_t *made, const char *dest,
                                   bool replace, unsigned fresh, const char **why);

// The same for a file made from one input (gzip, gunzip): `part` takes the input's mode under the
// mask, and for root its owner and group, whatever a file at `dest` has. Anybody else's `part` is
// their own; where the input's group isn't their own gid, its group gets no more than others.
typedef struct {
    uint16_t mode, uid, gid;                // the input's
    const fs_file_t *of;                    // it, open still: a program names it by that (apps/tar/card.c)
} files_perm_t;
files_install_t files_install_part_as(shell_t *sh, const char *cmd, const char *what,
                                      const char *part, const fs_id_t *made, const char *dest,
                                      bool replace, const files_perm_t *from, const char **why);

// A file as it was when it was read.
typedef struct {
    fs_id_t id;
    uint64_t size;
    fs_time_t mtime;
} files_seen_t;

// Delete the file at `path` if it is still that one and as it was, in one step: a file may be renamed while it is open, and another put
// there, and a program closes it before. FS_REVOKED: it is another one or was written to since, and stays.
fs_err_t files_remove_same(const fs_cred_t *who, const char *path, const files_seen_t *seen);

// Make every directory above `path` (absolute; "/sys/tz/zones.bundle" makes /sys and /sys/tz), and
// with `self` true, `path` itself too, through the file layer as `who`. A directory that exists
// already is fine, even where `who` may not change it. Returns FS_OK, or why one couldn't be
// made (FS_EXIST if a file is in the way, FS_ACCES if `who` may not make it).
// The layer's test of owner and mode applies inside, with `who`.
fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self);

// A line of pieces (strings, then NULL), with a newline added: to the messages (err) or the
// output. In pieces, so a long name isn't cut at shell_printf()'s 256 bytes (#884); a line
// that carries a name or a typed word goes this way. `err` is an int, not a bool: the parameter
// before `...` must not be one that default promotion changes (va_start, C17 7.16.1.4; #1129).
// Control characters in a piece show as '?' (a name from the card can't forge a line); a piece
// that is "\n" alone is a new line.
void files_say(shell_t *sh, int err, ...) __attribute__((sentinel));

// A name or path to the messages (err) or the output, its control characters shown as '?'.
void files_put_name(shell_t *sh, int err, const char *name);

// "<cmd>: <part>: exists (move or remove it)", for a writer whose temporary name (files/
// partname.h) is already taken: someone's file, never written over. In pieces, so a long name
// isn't cut at shell_eprintf()'s 256 bytes.
void files_part_exists(shell_t *sh, const char *cmd, const char *part);

// Is the name `name` a program that is installed in /var/bin, for the user `uid`, `user`, with the credential `who`? Not if a file of
// that name in their own `bin` comes first, and not a script.
bool files_byname_installed(const fs_cred_t *who, uint16_t uid, const char *user, const char *name);

#endif
