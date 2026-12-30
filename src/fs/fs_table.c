// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The open-file table (fs/fs_table.h; docs/design/ext4.md §4.3).
//
// Each entry counts its readers in three kinds: those that block a writer, those that stood aside
// (they read on and block only a remove or rename), and those revoked (they block nothing and
// will never read again). A yield moves the entry's readers on in a single step, without knowing
// who they are (the blocking ones aside; with a revoke, all of them to revoked): it moves the
// counts and moves on the entry's generations. A ticket records the generations at its open, so
// a handle that differs from its entry has stood aside (the aside generation) or been revoked
// (the revoke generation), and its close takes it off the count of the kind it is in now. A
// revoke moves both generations, as a revoked reader has also stood aside.
//
// Yielding readers are counted apart, and have a generation of their own in place of the revoke's:
// a writer that opens revokes them alone. A revoke takes them with the others.
//
// The generations are uint32_t: a reader can stay open across many log flushes, and each append
// is a yield. A reader open across exactly 2^32 yields of its file would read as not aside again;
// at one yield a second that is over a century.
//
// The counts are uint16_t. An open to read that would take a file's readers of all three kinds
// together past UINT16_MAX is refused as if the table were full (no other limit stops a caller
// opening one file without end), so a yield, which adds one kind to another, can't overflow.

#include "fs/fs_table.h"

#include <stddef.h>
#include <string.h>

typedef struct {
    fs_key_t key;
    uint32_t aside_gen;                 // moves on at every yield
    uint32_t revoke_gen;                // moves on at every yield that revokes
    uint32_t yielding_gen;              // moves on when the yielding readers are revoked
    uint16_t blocking;                  // readers that block a writer
    uint16_t aside;                     // readers that stood aside, not revoked
    uint16_t yielding;                  // readers that give way to anyone, not revoked
    uint16_t revoked;                   // readers revoked, not yet closed
    bool writer;
} entry_t;

static struct {
    entry_t e[FS_TABLE_ENTRIES];
    uint32_t epoch;                     // moves on at every reset
} table;

static unsigned readers(const entry_t *e) {
    return (unsigned)e->blocking + e->aside + e->yielding + e->revoked;
}

static bool entry_free(const entry_t *e) {
    return !e->writer && readers(e) == 0;
}

static bool key_eq(fs_key_t a, fs_key_t b) {
    return a.hi == b.hi && a.lo == b.lo;
}

static entry_t *find(fs_key_t key) {
    for (unsigned i = 0; i < FS_TABLE_ENTRIES; i++) {
        entry_t *e = &table.e[i];
        if (!entry_free(e) && key_eq(e->key, key))
            return e;
    }
    return NULL;
}

// The entry a ticket names, or NULL if the ticket isn't held or a reset outdated it.
static entry_t *entry_of(const fs_ticket_t *t) {
    if (!t->held || t->epoch != table.epoch || t->slot >= FS_TABLE_ENTRIES)
        return NULL;
    return &table.e[t->slot];
}

fs_table_result_t fs_table_open(fs_key_t key, bool write, fs_ticket_t *t) {
    return fs_table_open_within(key, write, t, FS_TABLE_ENTRIES);
}

static void give_way(entry_t *e) {
    e->revoked = (uint16_t)(e->revoked + e->yielding);
    e->yielding = 0;
    e->yielding_gen++;
}

static fs_table_result_t open_(fs_key_t key, bool write, bool yields, fs_ticket_t *t,
                               unsigned within) {
    memset(t, 0, sizeof(*t));
    entry_t *e = find(key);
    if (e) {
        if (e->writer || (write && e->blocking > 0))
            return FS_TABLE_BUSY;
        if (!write && readers(e) >= UINT16_MAX)
            return FS_TABLE_FULL;
    } else {
        if (fs_table_in_use() >= within)
            return FS_TABLE_FULL;
        for (unsigned i = 0; i < FS_TABLE_ENTRIES && !e; i++) {
            if (entry_free(&table.e[i]))
                e = &table.e[i];
        }
        if (!e)
            return FS_TABLE_FULL;
        // The generations carry on from the entry's last file: no ticket of this epoch still
        // names the entry, so their values don't matter, only that a ticket matches them.
        e->key = key;
    }
    if (write) {
        give_way(e);
        e->writer = true;
    } else if (yields) {
        e->yielding++;
    } else {
        e->blocking++;
    }
    *t = (fs_ticket_t){
        .epoch = table.epoch,
        .aside = e->aside_gen,
        .revoke = yields ? e->yielding_gen : e->revoke_gen,
        .slot = (uint8_t)(e - table.e),
        .write = write,
        .yields = yields,
        .held = true,
    };
    return FS_TABLE_OK;
}

fs_table_result_t fs_table_open_within(fs_key_t key, bool write, fs_ticket_t *t,
                                       unsigned within) {
    return open_(key, write, false, t, within);
}

fs_table_result_t fs_table_open_yielding(fs_key_t key, fs_ticket_t *t, unsigned within) {
    return open_(key, false, true, t, within);
}

void fs_table_close(fs_ticket_t *t) {
    entry_t *e = entry_of(t);
    if (e) {
        if (t->write)
            e->writer = false;
        else if (fs_table_revoked(t))
            e->revoked--;
        else if (t->yields)
            e->yielding--;
        else if (t->aside != e->aside_gen)
            e->aside--;
        else
            e->blocking--;
    }
    t->held = false;
}

unsigned fs_table_yield(fs_key_t key, bool revoke) {
    entry_t *e = find(key);
    if (!e)
        return 0;
    unsigned changed;
    e->aside_gen++;
    if (revoke) {
        changed = (unsigned)e->blocking + e->aside + e->yielding;
        give_way(e);
        e->revoked = (uint16_t)(e->revoked + e->blocking + e->aside);
        e->blocking = 0;
        e->aside = 0;
        e->revoke_gen++;
    } else {
        changed = e->blocking;
        e->aside += e->blocking;
        e->blocking = 0;
    }
    return changed;
}

void fs_table_give_way(fs_key_t key) {
    entry_t *e = find(key);
    if (e)
        give_way(e);
}

bool fs_table_busy(fs_key_t key) {
    const entry_t *e = find(key);
    return e && (e->writer || e->blocking > 0 || e->aside > 0);
}

unsigned fs_table_readers(fs_key_t key) {
    const entry_t *e = find(key);
    return e ? (unsigned)e->blocking + e->aside : 0;
}

bool fs_table_held(fs_key_t key) {
    const entry_t *e = find(key);
    return e && readers(e) > 0;
}

bool fs_table_written(fs_key_t key) {
    const entry_t *e = find(key);
    return e && e->writer;
}

void fs_table_take(fs_ticket_t *t) {
    entry_t *e = entry_of(t);
    if (!e || t->write || t->yields || fs_table_revoked(t))
        return;
    if (t->aside != e->aside_gen)
        e->aside--;
    else
        e->blocking--;
    e->revoked++;
    t->taken = true;
}

bool fs_table_aside(const fs_ticket_t *t) {
    const entry_t *e = entry_of(t);
    return e && !t->write && !t->yields && t->aside != e->aside_gen;
}

bool fs_table_revoked(const fs_ticket_t *t) {
    const entry_t *e = entry_of(t);
    return e && !t->write && (t->taken || t->revoke != (t->yields ? e->yielding_gen : e->revoke_gen));
}

void fs_table_reset(void) {
    uint32_t epoch = table.epoch + 1;
    memset(&table, 0, sizeof(table));
    table.epoch = epoch;
}

unsigned fs_table_in_use(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < FS_TABLE_ENTRIES; i++)
        n += !entry_free(&table.e[i]);
    return n;
}
