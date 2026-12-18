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
// or a path ending in "." or "..") is the backend's to answer, as FatFs does.

#ifndef SOS_FS_FS_BACKEND_H
#define SOS_FS_FS_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/fs.h"
#include "fs/fs_types.h"
#include "fs/fs_vol.h"

typedef struct fs_backend {
    // The backend refuses conflicting opens, and a remove or rename of an open file, itself,
    // before it creates, empties, removes or renames anything: FatFs does (its lock,
    // FF_FS_LOCK), and while phase 2 runs it is the referee, since callers not moved yet open
    // files without the layer (§4.3). Then the layer doesn't look a path up (key_of(), a
    // directory search over FatFs) before every open, remove and rename while a file is open,
    // which `tar x`, its archive open all along, would pay for every entry; it lets the
    // backend's FS_BUSY stand and enters an open in its table after it, from the open's key.
    // It still looks up a path in /sys/log when files are open, for the log's readers, as
    // logreaders.c does today. lwext4 has no lock: the ext4 backend says false, and the table
    // is the referee.
    bool own_lock;

    // Files. open() gives the file's key for the open-file table: the same key key_of() gives
    // for its path, and the same for every spelling of it. FS_O_APPEND is the backend's to
    // place. close() gives the file `*mtime` as its modification time when mtime is not NULL;
    // else a file written through the handle gets the clock's time.
    fs_err_t (*open)(fs_file_store_t *f, const char *path, unsigned flags, fs_key_t *key);
    fs_err_t (*read)(fs_file_store_t *f, void *buf, size_t n, size_t *got);
    fs_err_t (*write)(fs_file_store_t *f, const void *buf, size_t n, size_t *put);
    fs_err_t (*seek)(fs_file_store_t *f, uint64_t pos);
    uint64_t (*tell)(const fs_file_store_t *f);
    uint64_t (*size)(const fs_file_store_t *f);
    fs_err_t (*file_id)(const fs_file_store_t *f, fs_id_t *id);
    fs_err_t (*truncate)(fs_file_store_t *f);
    fs_err_t (*sync)(fs_file_store_t *f);
    // fs_sync_all(): everything written so far put on the card, with no handle. NULL in a
    // backend that holds nothing back outside its handles (FatFs, fs_mem): then FS_OK.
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
    fs_err_t (*mkdir)(const char *path);
    fs_err_t (*remove)(const char *path);
    fs_err_t (*rename)(const char *from, const char *to);
    // fs_rename() with FS_RENAME_REPLACE: an existing file at `to` replaced in one step. NULL in
    // a backend that can't (FatFs, and fs_mem with FatFs's lock): then FS_INVAL.
    fs_err_t (*replace)(const char *from, const char *to);
    fs_err_t (*set_times)(const char *path, int64_t mtime);
    // Whether the card holds `mtime` (UTC seconds) as a modification time: set_times() says
    // FS_INVAL for one it can't. Depends on the time alone (no card, no state); fs_time_ok().
    bool (*time_ok)(int64_t mtime);
    fs_err_t (*set_mode)(const char *path, unsigned mode);
    fs_err_t (*set_owner)(const char *path, uint16_t uid, uint16_t gid);
    fs_err_t (*space)(uint64_t *total, uint64_t *free_bytes);

    // The card mounted now: a new value at every mount, the same card's too.
    fs_card_t (*card_id)(void);
    // The key of the file at `path` (FS_NOENT or FS_NOPATH when there is none), for the busy
    // checks and the log readers' rule before anything is changed.
    fs_err_t (*key_of)(const char *path, fs_key_t *key);
    // One character's case fold as the backend compares names (fs_name_fold()); NULL for a
    // backend whose names are case-sensitive (ext4): then each character is itself.
    uint32_t (*name_fold)(uint32_t c);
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

#endif
