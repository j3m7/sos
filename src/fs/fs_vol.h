// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The volume's life for the card's own code (src/files/sdcard.c) only: mounting, unmounting,
// formatting, and what the card does underneath (#1198 part 2). Every other caller reaches the
// card through fs.h and finds it mounted or not (FS_NOCARD). No lwext4 header: sdcard.c
// says what happened in its own messages, from fs_why_t's words and the kinds below.
//
// Each call goes through the layer's entry pair (§4.6). A mount, an unmount and a format forget
// the open-file table: every handle open before is stale afterwards, as at a card change.

#ifndef SOS_FS_FS_VOL_H
#define SOS_FS_FS_VOL_H

#include <stddef.h>

#include "fs/fs.h"

typedef enum {
    FS_MOUNTED,                         // in use: `kind` names it ("ext4")
    FS_MOUNT_FAILED,                    // not mounted: *why says why
    FS_MOUNT_REFUSED,                   // a volume SOS doesn't use: `refusal` says why
} fs_mount_t;

// What the card's code saw, for the backend's own state below the volume: FS_CARD_UP once, when
// the card's driver starts (before the first mount), FS_CARD_OFF whenever the card's layer is
// let go (unmounted, gone, formatted, refused), FS_CARD_POLL from the main loop's card poll.
typedef enum {
    FS_CARD_UP,
    FS_CARD_OFF,
    FS_CARD_POLL,
} fs_card_event_t;

// Mount the volume on the card the caller has opened. *kind (if kind isn't NULL) names the
// mounted volume's kind, *refusal the refused one's; both are static strings, "" when there is
// none, and stay valid for the caller to keep. A failed or refused mount leaves nothing
// registered: no later call mounts a card behind the caller's back. The backend's card id has
// moved on when it returns (fs_card_id()), so a handle opened right after it stays valid.
// Until the next good mount, after an unmount, a format, or a mount that failed or was refused,
// fs_card_id() is 0.
fs_mount_t fs_mount(fs_why_t *why, const char **kind, const char **refusal);
void fs_unmount(void);

// The backend's words and code for "no card" ("card not ready"), for a caller that
// finds no card before it mounts and says so as a failed mount would ("mount failed: %s (%d)").
void fs_no_card(fs_why_t *why);

// The kind fs_format() makes ("ext4"), and the work memory it needs (bytes): the caller
// allocates it, so that a format refused for lack of memory says so before the card is touched.
const char *fs_format_kind(void);
size_t fs_format_work(void);
// Make an empty volume over the whole card, which the caller has opened and nothing has
// mounted. Not mounted afterwards: the caller mounts it.
fs_err_t fs_format(void *work, size_t work_len, fs_why_t *why);

// Record whose the card mounted now is (fs_card_owners(), fs.h), after the card's code has read
// its /sys/owners. It holds for this card alone: a mount, an unmount or a format forgets it.
// Nothing mounted: nothing recorded.
void fs_set_card_owners(fs_owners_t owners);

void fs_card_event(fs_card_event_t e);

// Work left from earlier calls, one bounded step a call, for the main loop's card poll: over
// ext4, a large file's removal (decision 29), cut 1 MB at a time. *more while there is more:
// call again on a later pass. A step refused (FS_NOMEM, FS_IO) is tried again later, after a
// wait the backend counts in calls; an error that left the card read-only ends the work until
// the next mount. Nothing to do (no card, or a backend that leaves no work): FS_OK, *more false.
fs_err_t fs_background(bool *more);

#endif
