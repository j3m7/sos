// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's open-file table (docs/design/ext4.md §4.3): which files are open, how many
// handles read each and whether one writes it, so that the layer can refuse a conflicting open
// and a remove or rename over an open file. Pure C, host tested (tests/test_fs_table.c).
//
// The rules:
//   - An open to read is refused while the file has a writer; several readers share one entry.
//   - An open to write is refused while the file has a writer or any reader that blocks one.
//   - A file with no entry yet, and no free entry for it, is refused as the table being full.
//   - Readers give way to the log (fs_table_yield()): before the log writer opens, removes,
//     renames or cuts a file, the file's readers stand aside (they read on but no longer block
//     a writer), and are revoked as well when what they read is freed or rewritten.
//   - A remove or rename over a file is refused while fs_table_busy() says so.
//
// The table knows files only by the key the backend gives (fs_key_t) and handles only by the
// ticket it gave each at open (fs_ticket_t). It holds no pointer to a handle, so a handle can
// live anywhere and be dropped on a stale card without the table hearing of it.
//
// One table, core 0 only for now and without a lock of its own: the layer's entry lock covers it
// once core 1 calls the layer (§4.6). The layer, not the table, decides when a yield applies
// (the writer's path is in /sys/log), and turns a revoked ticket into FS_REVOKED.

#ifndef SOS_FS_FS_TABLE_H
#define SOS_FS_FS_TABLE_H

#include <stdbool.h>
#include <stdint.h>

// 16 entries, as FatFs's lock gives today (FF_FS_LOCK). Distinct files open at once, not
// handles: readers of one file share an entry.
#define FS_TABLE_ENTRIES 16

// A file's identity, from the backend: over FatFs where the file's entry is (its directory's
// first cluster and the entry's offset, as FatFs's lock keys its slots), over ext4 the inode
// number and generation. The table only compares keys; it never reads meaning into them.
typedef struct {
    uint32_t hi, lo;
} fs_key_t;

// What an open says. The layer's error enum (fs.h, the next pull request) maps FS_TABLE_BUSY to
// FS_BUSY and FS_TABLE_FULL to FS_NFILE; until then the table has codes of its own, so that it
// doesn't depend on fs.h.
typedef enum {
    FS_TABLE_OK = 0,
    FS_TABLE_BUSY,                      // a conflicting open: the file has a writer, or readers
    FS_TABLE_FULL,                      // every entry holds another file (or this file has
                                        //   UINT16_MAX readers, which no caller reaches)
} fs_table_result_t;

// What a handle keeps of its open, for fs_table_close() and the questions below. The caller's
// memory, as the handle is; the fields are the table's. A ticket all zeros (a handle never
// opened, or one closed) is not held, so closing it or asking about it is harmless.
typedef struct {
    uint32_t epoch;                     // the table's reset count at open: a reset outdates it
    uint32_t aside;                     // the entry's aside generation at open
    uint32_t revoke;                    // the entry's revoke generation at open
    uint8_t slot;                       // the entry
    bool write;                         // the file's writer, else one of its readers
    bool held;                          // opened and not yet closed
} fs_ticket_t;

// Open `key` to read or to write. FS_TABLE_OK fills *t; anything else leaves it not held.
fs_table_result_t fs_table_open(fs_key_t key, bool write, fs_ticket_t *t);

// The handle closes: its entry counts one handle less (freed when nothing holds it), and *t is
// no longer held. A ticket not held, or from before fs_table_reset(), changes nothing.
void fs_table_close(fs_ticket_t *t);

// Readers give way to the log: every reader of `key` open now stands aside, so it no longer
// blocks a writer, and with `revoke` is revoked too. The layer calls it before the log writer's
// open (an append: revoke false, the readers read on; any other write: revoke true), remove,
// rename or truncate (revoke true). Readers that open afterwards are ordinary readers again. The
// file's writer, if any, is untouched. Returns how many readers this changed (stood aside, or
// newly revoked); 0 for a key not in the table.
unsigned fs_table_yield(fs_key_t key, bool revoke);

// Whether a remove or rename over `key` must be refused: a writer or any reader that isn't
// revoked holds it. Readers that stood aside without being revoked still read the file, so they
// count; revoked ones never read it again.
bool fs_table_busy(fs_key_t key);

// About one handle: whether it has stood aside (fs_table_yield() since its open, revoked or
// not), and whether it was revoked. A writer's ticket, one not held, and one from before a reset
// answer false to both.
bool fs_table_aside(const fs_ticket_t *t);
bool fs_table_revoked(const fs_ticket_t *t);

// The card changed (taken out, formatted, unmounted): forget every entry. Handles go stale by
// the layer's mount count; their tickets are outdated here, so closing them later does nothing.
void fs_table_reset(void);

// Entries in use now (tests, health).
unsigned fs_table_in_use(void);

#endif
