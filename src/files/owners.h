// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Whose the card is, and the card's shape per user (docs/design/permissions.md §5, §6):
//
//   - /sys/owners holds the configuration's id (8 bytes, cardkey_config_id(), files/cardkey.h),
//     written by `sd format`. At every mount it is compared with this configuration's, and the
//     file layer is told (fs_set_card_owners()): a card without the file, or whose file names
//     another configuration, is *not adopted*, and the layer refuses every ordinary credential
//     on every path (fs.h). Root and the firmware use it as always; nothing runs from it.
//   - On an adopted card only, every mount puts the layout right (each directory of §5's table,
//     stage_layout()), and each user's home (/home/<name>, 0700) and staging directory
//     (/var/tmp/<uid>, 0700): made if missing, owner and mode set where they differ, logged. A
//     home or staging directory whose owner is someone else is left alone, and logged. Then the
//     sweep: the system's staging directories as the system, and each /var/tmp/<uid> as its
//     user, or as the system when the number is no user now.
//
//   - A user's mail directory, /var/mail/<uid> (0700, the user's; root's is /var/mail/0), is made
//     the same way, and an empty /var/mail/_state (the shape from before mail was per user) is
//     removed at the mount (permissions.md §9).
//
//   - `sd adopt` (owners_adopt()) takes a card whose file names another configuration: the former
//     users' doors shut (their homes given to root, the scheduled entries switched off, the
//     staging directories emptied), then this configuration's id written, and the card mounted
//     as adopted. A card without the file is not adopted this way: root copies it off and formats.
//
// Pure C over the file layer, host tested (tests/test_owners.c). The users come from the caller
// (sdcard.c: the configuration's, with files_cred_own()'s records).

#ifndef SOS_FILES_OWNERS_H
#define SOS_FILES_OWNERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/stage.h"
#include "fs/fs.h"

#define OWNERS_ID_LEN 8

// A user of this configuration, root aside. `cred`: the user's own record (files_cred_own()), or
// NULL when there is none: then the user's staging directory isn't swept this mount.
typedef struct {
    uint16_t uid;
    const char *name;
    const fs_cred_t *cred;
} owners_user_t;

// /sys/owners, as the system: the id as 16 hex digits and a newline, root's, 0644. FS_OK or why
// not.
fs_err_t owners_write(const uint8_t id[OWNERS_ID_LEN]);

// What /sys/owners says against `ours` (NULL: this board has no id yet, so no card is ours):
// FS_OWNERS_OURS, FS_OWNERS_NONE (no file), FS_OWNERS_OTHER (another id, a file that isn't one,
// or one that can't be read).
fs_owners_t owners_read(const uint8_t *ours);

// Why the last owners_mount() couldn't read /sys/owners: FS_OK when it could, or there is no
// file. Then the card is FS_OWNERS_OTHER to the layer, though nothing says it is another's.
fs_err_t owners_unread(void);

// The mount's part (sdcard.c, right after the layer mounts): owners_read(), the layer told, and
// on an adopted card the repair, the users' directories and the sweep. `say` gets each line for
// the log (NULL: nothing said). Returns what the card is.
fs_owners_t owners_mount(const uint8_t *ours, const owners_user_t *users, unsigned n,
                         stage_say_fn say, void *arg);

// `user add`'s part: the new user's home and staging directory, on a mounted card that is adopted
// (nothing otherwise: the next mount makes them). FS_OK, FS_NOCARD with no card or one not
// adopted, or the failure.
fs_err_t owners_user_add(const owners_user_t *u, stage_say_fn say, void *arg);

// What `sd adopt` did (owners_adopt()), for the caller's record of root's change.
typedef struct {
    unsigned homes_kept;                // a user of this configuration has the name and the uid
    unsigned homes_taken;               // given to root, 0700
    unsigned home_files_taken;          // entries of /home that aren't directories, given to root
    unsigned mail_kept;                 // /var/mail/<uid> of a user whose home was kept
    unsigned mail_taken;                // the others, given to root, 0700 (and what else is root's to see)
    unsigned entries_off;               // scheduled entries of root's switched off
    unsigned entries_removed;           // scheduled entries of users' removed
    bool programs_closed;               // /var/bin has something in it: 0700 now
    bool libraries_closed;              // the same of /var/lib
    unsigned set_aside;                 // what an unfinished `pkg` left in /var/apps, renamed
    bool boot_off;                      // the boot script (CARD_AUTORUN) was marked to run, and isn't any more
    unsigned gates_reset;               // runtime gates whose owner or mode was put back (groups.md §5.2)
    unsigned staging_emptied;           // /var/tmp/<uid> directories looked at
    unsigned files_removed;             // the entries (files, links, directories) taken out of them
    unsigned loose;                     // top-level entries of the card that aren't root's
} owners_adopt_report_t;

typedef enum {
    OWNERS_ADOPT_DONE,                  // the card is adopted: this configuration's id is in
    OWNERS_ADOPT_NO_FILE,               // no /sys/owners: refused, copy off and `sd format`
    OWNERS_ADOPT_ALREADY,               // the card is this configuration's already
    OWNERS_ADOPT_FAILED,                // a step failed (said): the id isn't written
    OWNERS_ADOPT_NOT_ROOT,              // refused: root's alone
} owners_adopt_result_t;

// Switches off every scheduled entry of root's on the card and removes the others (cron.c's
// cron_switch_all_off()): NULL with the number switched off in *count and the number removed in
// *removed, or why it couldn't (then the card is not adopted).
typedef const char *(*owners_cron_off_fn)(unsigned *count, unsigned *removed);

// `sd adopt` (docs/design/permissions.md §6), for root alone (`who` passes as root, else
// OWNERS_ADOPT_NOT_ROOT and nothing is touched), on the mounted card whose /sys/owners names
// another configuration. `users`: this configuration's, as for owners_mount(); `cron_off` may be
// NULL (nothing scheduled). In order:
//   - every home (a directory of /home) is kept only if a user has both its name and its owner's
//     uid; any other is given to root, at 0700, and not walked: what is inside keeps its old
//     numbers and only root reaches it;
//   - every per-user mail directory (/var/mail/<uid>) goes the way of that uid's home: kept if a
//     user of this configuration has the uid and the home of that user was kept (the directory is
//     the uid's), else given to root, at 0700; anything else in /var/mail that isn't root's is
//     given to root; /var/conf/mail/<uid> are root's already and stay (the passwords' seals don't
//     open under another configuration in any case);
//   - (an entry of /home that isn't a directory is given to root too, and counted apart)
//   - every scheduled entry is switched off, and every staging directory /var/tmp/<uid> emptied
//     whole: files, links (not followed) and directories, as deep as the path buffer goes;
//   - the boot script (CARD_AUTORUN) loses its execute flag: the boot would run it as root;
//   - every runtime gate (/sys/bin/<runtime>, groups.md §5.2) is put back to root's owner and its
//     default mode: a gate names its group by gid, which may be a new group's now;
//   - the top-level entries of the card that aren't root's are named;
//   - this configuration's id is written to /sys/owners, last, and the card is mounted as adopted
//     (owners_mount(): the repair, the users' homes and the sweep).
// `say` gets a line for each thing kept or taken, and the refusals. A step that fails ends it
// before the id is written: the card stays not adopted, and `sd adopt` can be run again. `rep`
// may be NULL. Repeating an adopt that stopped half way takes nothing twice.
owners_adopt_result_t owners_adopt(const fs_cred_t *who, const uint8_t *ours,
                                   const owners_user_t *users, unsigned n,
                                   owners_cron_off_fn cron_off, stage_say_fn say, void *arg,
                                   owners_adopt_report_t *rep);

// `sd adopt lost`: owners_adopt() for a card whose file the mount found and which is now gone or
// can't be read. owners_adopt() refuses such a card and names this. A card the mount found no file
// on is refused by both.
owners_adopt_result_t owners_adopt_lost(const fs_cred_t *who, const uint8_t *ours,
                                        const owners_user_t *users, unsigned n,
                                        owners_cron_off_fn cron_off, stage_say_fn say, void *arg,
                                        owners_adopt_report_t *rep);
// Before the question: the refusal owners_adopt_lost() would give, said; else OWNERS_ADOPT_DONE,
// with the homes and the top of the card said.
owners_adopt_result_t owners_adopt_lost_show(const fs_cred_t *who, const uint8_t *ours,
                                             stage_say_fn say, void *arg);

// /home/<name> into `out` (`cap` bytes).
void owners_home(const char *name, char *out, size_t cap);

#endif
