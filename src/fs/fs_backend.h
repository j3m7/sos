// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a backend gives the file layer (docs/design/ext4.md §4.5): a table of functions, one per
// thing a file system does. Internal to src/fs and the tests; callers use fs.h.
//
// The layer does everything that is the same over every backend before it calls one: the
// write check, the open-file table, the log readers' rule, the handle records, stale handles.
// A backend only does what it is asked, and answers with fs_err_t codes already mapped from
// its own. Handles come as their backend storage (fs_file_store_t, fs_dir_store_t), into which
// the backend puts its own state; each backend static-asserts that its state fits.
//
// Paths are absolute, as the caller gave them. A name that is a directory "itself" (the root,
// or a path ending in "." or "..") is the backend's to answer.

#ifndef SOS_FS_FS_BACKEND_H
#define SOS_FS_FS_BACKEND_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "fs/fs.h"
#include "fs/fs_types.h"
#include "fs/fs_vol.h"

// The card's room, for the reserves the layer keeps for root (permissions.md §11): its size and
// free space in bytes, and its inodes, all and free.
typedef struct {
    uint64_t total, free_bytes;
    uint32_t inodes, free_inodes;
} fs_room_t;

typedef struct fs_backend {
    // Files. open() gives the file's key for the open-file table: the same key key_of() gives
    // for its path, and the same for every spelling of it. FS_O_APPEND is the backend's to
    // place. close() gives the file `*mtime` as its modification time when mtime is not NULL;
    // else a file written through the handle gets the clock's time.
    // A create gives the file fs_made_owner()'s owner and mode for `who` and the flags, in the
    // step that makes it, so that no file is ever another's or wider for a moment.
    fs_err_t (*open)(fs_file_store_t *f, const fs_cred_t *who, const char *path, unsigned flags,
                     fs_key_t *key);
    fs_err_t (*read)(fs_file_store_t *f, void *buf, size_t n, size_t *got);
    fs_err_t (*write)(fs_file_store_t *f, const void *buf, size_t n, size_t *put);
    fs_err_t (*seek)(fs_file_store_t *f, uint64_t pos);
    uint64_t (*tell)(const fs_file_store_t *f);
    uint64_t (*size)(const fs_file_store_t *f);
    fs_err_t (*file_id)(const fs_file_store_t *f, fs_id_t *id);
    fs_err_t (*truncate)(fs_file_store_t *f);
    fs_err_t (*sync)(fs_file_store_t *f);
    // fs_sync_all(): everything written so far put on the card, with no handle. NULL in a
    // backend that holds nothing back outside its handles (fs_mem): then FS_OK.
    fs_err_t (*sync_all)(void);
    fs_err_t (*close)(fs_file_store_t *f, const int64_t *mtime);

    // Names and directories.
    fs_err_t (*stat)(const char *path, fs_stat_t *st);
    fs_err_t (*opendir)(fs_dir_store_t *d, const char *path);
    fs_err_t (*readdir)(fs_dir_store_t *d, fs_stat_t *st);
    uint64_t (*dir_size)(const fs_dir_store_t *d);
    fs_err_t (*dir_id)(const fs_dir_store_t *d, fs_id_t *id);
    uint64_t (*dir_tell)(const fs_dir_store_t *d);
    fs_err_t (*dir_seek)(fs_dir_store_t *d, uint64_t pos);
    fs_err_t (*closedir)(fs_dir_store_t *d);
    // flags: FS_O_PRIVATE or 0. The owner and mode as for open().
    fs_err_t (*mkdir)(const fs_cred_t *who, const char *path, unsigned flags);
    fs_err_t (*remove)(const char *path);
    fs_err_t (*rename)(const char *from, const char *to);
    // fs_rename() with FS_RENAME_REPLACE: an existing file at `to` replaced in one step. NULL in
    // a backend that can't: then FS_INVAL.
    fs_err_t (*replace)(const char *from, const char *to);
    fs_err_t (*set_times)(const char *path, int64_t mtime);
    // Whether the card holds `mtime` (UTC seconds) as a modification time: set_times() says
    // FS_INVAL for one it can't. Depends on the time alone (no card, no state); fs_time_ok().
    bool (*time_ok)(int64_t mtime);
    fs_err_t (*set_mode)(const char *path, unsigned mode);
    fs_err_t (*set_owner)(const char *path, uint16_t uid, uint16_t gid);
    fs_err_t (*space)(uint64_t *total, uint64_t *free_bytes);
    // The room as above, read from what the backend already holds (ext4's superblock in memory):
    // cheap, but the layer caches it all the same. NULL in a backend with no inodes to count:
    // then the layer keeps no reserve.
    fs_err_t (*room)(fs_room_t *r);

    // The card mounted now: a new value at every mount, the same card's too.
    fs_card_t (*card_id)(void);
    // The key of the file at `path` (FS_NOENT or FS_NOPATH when there is none), for the busy
    // checks and the log readers' rule before anything is changed.
    fs_err_t (*key_of)(const char *path, fs_key_t *key);
    // The volume (fs_vol.h, fs_volume()). NULL in a backend without them: then fs_mount() fails
    // with FS_NOCARD's words, fs_format() and fs_volume() say FS_NOCARD with them, and the rest
    // do nothing. kind: what format() makes; format_work: the bytes of work memory it needs;
    // no_card: its words for "no card" (fs_no_card()). mount() moves card_id() on itself, before
    // it returns; mount(), format() and volume() fill *why on every failure, FS_NOCARD included.
    const char *kind;
    size_t format_work;
    fs_why_t no_card;
    fs_mount_t (*mount)(fs_why_t *why, const char **kind, const char **refusal);
    void (*unmount)(void);
    fs_err_t (*format)(void *work, size_t work_len, fs_why_t *why);
    fs_err_t (*volume)(fs_volume_t *v, unsigned flags, fs_why_t *why);
    void (*card_event)(fs_card_event_t e);
    // fs_background(): one bounded step of work left from earlier calls; *more when there is
    // more. NULL in a backend that leaves none.
    fs_err_t (*background)(bool *more);
    // fs_heap_growth(): the SRAM the backend may still take for itself (ext4_mem_sram_growth()).
    // NULL in a backend that takes none of its own.
    size_t (*heap_growth)(size_t pool_taken);
} fs_backend_t;

// Whether a name read from a card is one a listing may give: not empty (that ends a listing) and
// without a '/' (no path spells it). A backend skips any other entry, as it skips "." and "..";
// the layer checks again.
static inline bool fs_name_listable(const char *name) {
    return name[0] && !strchr(name, '/');
}

// What a create by `who` makes (permissions.md §3), for every backend alike.
typedef struct {
    uint16_t uid, gid, mode;            // mode: the permission bits, under FS_UMASK
} fs_owner_t;

// The owner and mode of a file (dir false) or directory a create by `who` makes, with the open's
// flags (FS_O_PRIVATE): the credential's uid and gid, or 0 and 0 for root and the system.
fs_owner_t fs_made_owner(const fs_cred_t *who, bool dir, unsigned flags);

#endif
