// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's backend in memory, for host tests (docs/design/ext4.md §4.5). It answers as
// an exFAT card does through SOS's FatFs backend, so that the layer's tests, and the callers'
// once they move (#1196), give the same results on both: names match without case (ASCII
// only), trailing dots and spaces are dropped, a missing directory on the way is FS_NOPATH,
// and a short write is FS_NOSPC. Host only: fs_mem.c lists each choice.
//
// Limits: 64 entries (files and directories, the root apart; one more is FS_NOSPC, as an exFAT
// directory that can't take another entry), and a capacity for the files' bytes, 1 MiB unless a
// test sets another. Files live on the heap. A test program that needs more entries (tar's, past
// the 4096 paths it remembers) defines FS_MEM_ENTRIES for its whole target.

#ifndef SOS_FS_FS_MEM_H
#define SOS_FS_FS_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "fs/fs_backend.h"

#ifndef FS_MEM_ENTRIES
#define FS_MEM_ENTRIES 64
#endif
#define FS_MEM_CAPACITY (1024u * 1024u)

extern const fs_backend_t fs_mem_backend;

// The backend to give fs_init() after fs_mem_reset(): fs_mem_backend (own_lock false) for
// `on` false; for `on` true the same backend with own_lock set, which then refuses conflicting
// opens, removes and renames itself, as FatFs's lock does (fs_mem.c lists its rules), so the
// layer's tests cover both ways the layer can work. fs_mem_reset() turns it off.
const fs_backend_t *fs_mem_own_lock(bool on);

// The backend's calls, for fs_mem_fail() and fs_mem_calls().
typedef enum {
    FS_MEM_OPEN, FS_MEM_READ, FS_MEM_WRITE, FS_MEM_SEEK, FS_MEM_TELL, FS_MEM_SIZE,
    FS_MEM_FILE_ID, FS_MEM_TRUNCATE, FS_MEM_SYNC, FS_MEM_CLOSE, FS_MEM_STAT, FS_MEM_OPENDIR,
    FS_MEM_READDIR, FS_MEM_DIR_SIZE, FS_MEM_DIR_TELL, FS_MEM_DIR_SEEK, FS_MEM_CLOSEDIR,
    FS_MEM_MKDIR, FS_MEM_REMOVE, FS_MEM_RENAME, FS_MEM_SET_TIMES, FS_MEM_SET_MODE,
    FS_MEM_SET_OWNER, FS_MEM_SPACE, FS_MEM_CARD_ID, FS_MEM_KEY_OF, FS_MEM_DIR_ID,
    FS_MEM_MOUNT, FS_MEM_UNMOUNT, FS_MEM_FORMAT, FS_MEM_VOLUME, FS_MEM_CARD_EVENT,
    FS_MEM_OPS
} fs_mem_op_t;

// An empty card, the default capacity, the clock at 0, no failure set and every count at 0, and
// the hooks below off (no read limit, no watch, sizes now). The card id moves on, as at a mount.
void fs_mem_reset(void);

// The nth call of `op` from now (1: the next) fails with `err`, once, changing nothing (but a
// close, which lets go of the file first, as f_close()'s wrap does in the firmware). Calls
// that return a value rather than an fs_err_t (tell, size, dir_size, dir_tell, card_id) can't
// fail. One failure set at a time per call; `nth` 0 clears it.
void fs_mem_fail(fs_mem_op_t op, unsigned nth, fs_err_t err);

// The nth call of `op` from now and every one after it fail with `err`, changing nothing, until
// fs_mem_fail() on the same call clears it (a rename or a remove that keeps failing).
void fs_mem_fail_from(fs_mem_op_t op, unsigned nth, fs_err_t err);

// How many times the layer called `op` since fs_mem_reset().
unsigned fs_mem_calls(fs_mem_op_t op);

// Each read gives at most `n` bytes (a short read, as a slow source would give); 0, no limit.
void fs_mem_read_max(size_t n);

// `fn` is called at the start of each read, write, seek, truncate, sync and close of a handle
// whose file is still there, before it is done or fails: the call, the file's identity (as
// fs_file_id() gives it: 0 while it is empty) and its size as the handle knows it. It may change
// the card with fs_mem_put() (a file that shrinks under a reader). NULL stops it.
typedef void fs_mem_watch_fn(fs_mem_op_t op, fs_id_t id, uint64_t size);
void fs_mem_watch(fs_mem_watch_fn *fn);

// With `on`, fs_stat() and fs_readdir() give a file's size as its directory entry has it, as
// FatFs's f_stat() and f_readdir() do: written when the file is made or emptied (0), at fs_sync()
// and at the close of a handle that wrote it, and by fs_mem_put(). Off, the size now.
void fs_mem_entry_sizes(bool on);

// With `on`, a directory is stamped with the clock whenever an entry is made in it, removed from
// it, or renamed into or out of it, as the ext4 backend stamps one (docs/design/ext4.md §4.4);
// off, as FatFs, only when it is made (decision 21). fs_mem_reset() turns it off.
void fs_mem_stamp_dirs(bool on);

// Directory handles open now, and in *most (if not NULL) the most open at once since
// fs_mem_reset(). A card change forgets them, as a mount does FatFs's.
unsigned fs_mem_dirs_open(unsigned *most);

// The card's size for files' bytes (fs_space()'s total).
void fs_mem_set_capacity(uint64_t bytes);

// A file put in with these contents (replacing one there), its directories made as needed, and
// stamped with the clock; read back with fs_mem_get(), which copies up to `cap` bytes and
// gives the file's whole size in *n. Neither counts as a call, and neither fails on purpose.
fs_err_t fs_mem_put(const char *path, const void *data, size_t n);
fs_err_t fs_mem_get(const char *path, void *buf, size_t cap, size_t *n);

// The card changes: its id moves on (every handle goes stale), and its files stay with
// `keep_files` (the same card mounted again) or are gone (another card).
void fs_mem_card_change(bool keep_files);

// The clock that stamps a written file at its close (UTC seconds; 0, the start, stamps none).
void fs_mem_set_time(int64_t t);

// Files open now: opens that succeeded and haven't closed (a card change forgets them, and a
// handle from before it closing changes nothing). And the opens since fs_mem_reset() that asked
// to write (any flag but FS_O_READ, as FatFs counts any mode bit but FA_READ), refused or not:
// for a caller that only reads, 0.
unsigned fs_mem_open_files(void);
unsigned fs_mem_write_opens(void);

// The size fs_stat() and fs_readdir() give the file at `path`, without the bytes behind it (a
// size no test could hold, as exFAT's past 4 GB); its handles still see the bytes it holds.
// Until any change to the file's size, or `size` 0.
fs_err_t fs_mem_set_size(const char *path, uint64_t size);

// The volume (fs/fs_vol.h). The card starts mounted (fs_mem_reset()); while it isn't, every path
// call and space say FS_NOCARD. A mount moves the card id on and keeps the files; an unmount
// moves it on too. A format empties the card and leaves it unmounted. fs_mem_fail() on
// FS_MEM_MOUNT makes the next mount FS_MOUNT_FAILED, its why the code's words and the code;
// fs_mem_refuse() makes every mount FS_MOUNT_REFUSED naming `kind` until it is called with NULL.
#define FS_MEM_KIND "exFAT"
#define FS_MEM_FORMAT_WORK 4096u
#define FS_MEM_UNIT 32768u
void fs_mem_refuse(const char *kind);
bool fs_mem_mounted(void);
// The last card event the layer passed on, -1 for none since fs_mem_reset().
int fs_mem_last_card_event(void);

#endif
