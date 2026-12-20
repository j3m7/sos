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

// The mount's part (sdcard.c, right after the layer mounts): owners_read(), the layer told, and
// on an adopted card the repair, the users' directories and the sweep. `say` gets each line for
// the log (NULL: nothing said). Returns what the card is.
fs_owners_t owners_mount(const uint8_t *ours, const owners_user_t *users, unsigned n,
                         stage_say_fn say, void *arg);

// `user add`'s part: the new user's home and staging directory, on a mounted card that is adopted
// (nothing otherwise: the next mount makes them). FS_OK, FS_NOCARD with no card or one not
// adopted, or the failure.
fs_err_t owners_user_add(const owners_user_t *u, stage_say_fn say, void *arg);

// /home/<name> into `out` (`cap` bytes).
void owners_home(const char *name, char *out, size_t cap);

#endif
