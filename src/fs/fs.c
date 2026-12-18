// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer (fs.h; docs/design/ext4.md §4). What it adds to a backend:
//   - the write check (decisions 13, 18): today's files_write_allowed() rule, in every call
//     that changes a path, so no caller can forget it;
//   - the open-file table (fs_table.c, §4.3): conflicting opens and a remove or rename over an
//     open file are FS_BUSY, and readers of a log file give way to the log's writer;
//   - card changes (decision 19): a handle opened on another card is FS_STALE;
//   - owners (§4.6 rule 4): a record per open handle, so fs_close_owner() can close a job's.
//
// State: the backend, the card last seen, and the records. Nothing else, and nothing a caller
// can reach but through the calls (§4.6 rule 1).

#include "fs/fs.h"
#include "fs/fs_vol.h"

#include <assert.h>
#include <string.h>

#include "files/path.h"
#include "fs/fs_backend.h"
#include "fs/fs_table.h"

_Static_assert(sizeof(fs_stat_t) == 288, "fs_stat_t is 288 bytes (ext4.md §4.1)");
_Static_assert(FS_HANDLES <= UINT8_MAX, "a record index fits fs_part_t.rec");

const fs_cred_t FS_ROOT = { .flags = FS_CRED_ROOT, .owner = FS_OWNER_CORE0 };
// The unprivileged credential: "nobody", the uid 65534 (users.md §7). No flag, whoever asks
// with it; privilege is the flag, never the uid.
const fs_cred_t FS_USER = { .uid = FS_UID_NOBODY, .gid = FS_UID_NOBODY, .owner = FS_OWNER_CORE0 };
const fs_cred_t FS_SYSTEM = { .flags = FS_CRED_SYSTEM, .owner = FS_OWNER_CORE0 };

// The layer's own record of an open handle (§4.6 rule 4). The handle points back at it by
// index and cookie; the record points at the handle only so fs_close_owner() can close it, and
// nothing else follows that pointer: a caller that drops a handle on a stale card leaves a
// record that the card change has already dropped. Handles are never linked to each other.
typedef struct {
    void *handle;                       // the caller's fs_file_t or fs_dir_t
    uint32_t cookie;                    // 0: the record is free
    fs_card_t card;
    uint8_t owner;
    bool dir;
} record_t;

static const fs_backend_t *backend;
static fs_card_t card_seen;             // the backend's card id at the last call
// Let go by fs_unmount(), fs_format() or a mount that didn't mount, until a mount does:
// fs_card_id() says 0 meanwhile (decision Q5). False at start: before the first mount the
// backend's id is 0 already.
static bool unmounted;
static fs_card_t last_mounted;          // the card id when the volume was last let go

// The volume is let go: the card it was is kept for fs_card_last().
static void let_go(void) {
    if (!unmounted)
        last_mounted = card_seen;
    unmounted = true;
}
static record_t records[FS_HANDLES];
static uint32_t cookies;                // the last cookie given

// The entry pair (§4.6): every public call goes in and out through these. They do nothing
// while only core 0 calls the layer; once core 1 calls it too, they take and give back the
// layer's recursive mutex, which covers everything below, the open-file table and the backend
// included.
static inline void fs_enter(void) {
}

static inline void fs_leave(void) {
}

// --- the card and the records ---------------------------------------------------------------

static void forget_all(void) {
    fs_table_reset();
    memset(records, 0, sizeof records);
}

// At every call: if the card moved on since the last one, every handle is stale. The table
// forgets its files and the records go, so a stale handle holds nothing a new card needs.
static void follow_card(void) {
    if (!backend)
        return;
    fs_card_t now = backend->card_id();
    if (now != card_seen) {
        forget_all();
        card_seen = now;
    }
}

void fs_init(const fs_backend_t *b) {
    fs_enter();
    backend = b;
    // Once, at start (the board's main.c; each host test's setup): the backend's own mount state
    // is where it starts, mounted or before its first mount, so the layer starts as mounted.
    unmounted = false;
    last_mounted = 0;
    forget_all();
    card_seen = b ? b->card_id() : 0;
    fs_leave();
}

// Outside the entry pair: it reads only `backend`, which fs_init() sets once at start, and the
// backend's fold depends on c alone (no card, no state). Callers fold every character of a
// name, so once the pair holds a mutex (§4.6) it would be taken once a character for nothing.
uint32_t fs_name_fold(uint32_t c) {
    return backend && backend->name_fold ? backend->name_fold(c) : c;
}

// Outside the entry pair, as fs_name_fold(): the backend's answer depends on the time alone.
bool fs_time_ok(int64_t mtime) {
    return backend && backend->time_ok && backend->time_ok(mtime);
}

bool fs_dated(int64_t mtime) {
    return mtime != 0 || fs_time_ok(0);
}

static int record_free(void) {
    for (int i = 0; i < FS_HANDLES; i++)
        if (!records[i].cookie)
            return i;
    return -1;
}

static void record_fill(int i, fs_part_t *part, void *handle, const fs_cred_t *who, bool dir) {
    if (++cookies == 0)
        cookies = 1;
    records[i] = (record_t){ .handle = handle, .cookie = cookies, .card = card_seen,
                             .owner = who->owner, .dir = dir };
    *part = (fs_part_t){ .card = card_seen, .cookie = cookies, .rec = (uint8_t)i };
}

// Whether a handle is open on the card mounted now. A closed handle, one whose open failed, one
// from before a card change and a copy of a handle (another address) all fail it; the cookie
// makes a stranger's bytes matching by chance unlikely, and the address check makes it the
// handle's own record.
static bool part_open(const fs_part_t *part, const void *handle) {
    if (!backend || part->card != card_seen || part->rec >= FS_HANDLES || !part->cookie)
        return false;
    const record_t *r = &records[part->rec];
    return r->cookie == part->cookie && r->handle == handle && r->card == part->card;
}

// The record of a handle at this address, if one is open there. Found by the address alone, so
// that a new handle's bytes are not read before its first open (they may be uninitialized).
static int record_at(const void *handle) {
    for (int i = 0; i < FS_HANDLES; i++)
        if (records[i].cookie && records[i].handle == handle)
            return i;
    return -1;
}

static void part_drop(fs_part_t *part) {
    if (part->rec < FS_HANDLES && records[part->rec].cookie == part->cookie)
        records[part->rec] = (record_t){ 0 };
    part->cookie = 0;
}

// --- the checks -----------------------------------------------------------------------------

// The write check, the one rule (files_write_allowed(), src/files/files.c, asks it with a shell's
// credential): a protected path (/sys, /var itself, /var/conf) is changed only with root's flag
// or by the firmware from fixed sources. The flag, never the uid.
bool fs_may_change(const fs_cred_t *who, const char *path) {
    return !path_is_protected(path) || (who->flags & (FS_CRED_ROOT | FS_CRED_SYSTEM));
}

static fs_err_t table_err(fs_table_result_t r) {
    return r == FS_TABLE_OK ? FS_OK : r == FS_TABLE_BUSY ? FS_BUSY : FS_NFILE;
}

// FS_NOTDIR too: over ext4 a file on the way, where FatFs says FS_NOPATH.
static bool not_found(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// Whether a failed lookup (other than "not found") of a path in /sys/log, made only for the
// log's yield, may be passed over: with a backend that has its own lock it may, and the call
// goes on without the yield. That is today's rule (logreaders.c's writer_at() takes a failed
// probe as nothing to revoke and lets the real call run), and over FatFs the lookup can fail
// for a reason of its own: it opens the file to read, which takes a lock slot, so with all 16
// held it is FR_TOO_MANY_OPEN_FILES while the remove or rename itself, which needs no slot,
// would succeed. Nothing goes unseen: the backend's lock still refuses a busy file, and FatFs's
// wraps revoke the readers they released. Without its own lock the table is the only referee,
// and the call stops.
static bool log_lookup_failed(void) {
    return backend->own_lock;
}

// Before a remove of `path`, or a rename from or to it (§4.3), when the table has files in it
// (with nothing open there is nothing to find, and key_of() costs a directory lookup over
// FatFs):
//   - with `yield` (a remove, a rename's source) and `path` in /sys/log, the file's readers are
//     revoked, as logreaders.c does today: only the name that goes away, so a rename refused
//     because its destination exists revokes no one;
//   - a file still open is FS_BUSY, unless the backend refuses that itself (own_lock): then
//     only a path in /sys/log is looked up, for the yield.
// A name that isn't there passes, for the backend to say so; any other failure of the lookup
// stops the call, since a busy file might go unseen (log_lookup_failed() for own_lock).
static fs_err_t clear_to_change(const char *path, bool yield) {
    if (fs_table_in_use() == 0)
        return FS_OK;
    bool log = yield && path_is_in_log_dir(path);
    if (backend->own_lock && !log)
        return FS_OK;
    fs_key_t key;
    fs_err_t err = backend->key_of(path, &key);
    if (not_found(err) || (err != FS_OK && log_lookup_failed()))
        return FS_OK;
    if (err != FS_OK)
        return err;
    if (log)
        fs_table_yield(key, true);
    return !backend->own_lock && fs_table_busy(key) ? FS_BUSY : FS_OK;
}

// The paths every backend refuses alike (ext4.md §15, decision 25): one not absolute, and one
// with a control character, DEL or one of "*:<>?| (FatFs read a ':' as a drive and cut a path
// at a control character; the rest FAT can't hold, until phase 4 keeps only the first two).
// '/' and '\' both separate, in every backend.
static bool path_ok(const char *path) {
    if (*path != '/' && *path != '\\')
        return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        if (*p < 0x20 || *p == 0x7F || (*p < 0x80 && strchr("\"*:<>?|", *p)))
            return false;
    return true;
}

static bool flags_valid(unsigned flags) {
    if (flags & ~(FS_O_READ | FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_TRUNC | FS_O_APPEND))
        return false;
    if (!(flags & (FS_O_READ | FS_O_WRITE)))
        return false;
    if ((flags & (FS_O_EXCL | FS_O_TRUNC)) && !(flags & FS_O_CREATE))
        return false;
    return (flags & (FS_O_EXCL | FS_O_TRUNC)) != (FS_O_EXCL | FS_O_TRUNC);
}

// --- files ----------------------------------------------------------------------------------

static fs_err_t file_close(fs_file_t *f, const int64_t *mtime) {
    fs_err_t err = backend->close(&f->store, mtime);
    fs_table_close(&f->ticket);
    part_drop(&f->part);
    return err;
}

// The open, in an order that changes nothing on a refusal: no file is created or emptied for an
// open the table then refuses.
//   1. A record for the handle, or FS_NFILE.
//   2. When the table has files in it, the file's key from its path: the log's readers give way
//      to a writer, then the table takes the open or refuses it (FS_BUSY, FS_NFILE), all before
//      the backend opens, creates or truncates. A file not there yet can't conflict; with the
//      table full it is refused here, before it is created.
//   3. The backend opens, and gives the key. With the table empty, step 2 was skipped (nothing
//      to conflict with, and key_of() costs a lookup over FatFs): the table takes the open now
//      and can't refuse it.
// A backend with its own lock (fs_backend.h) refuses conflicts itself before it changes
// anything, so step 2 is only the log's yield, for a writer of a path in /sys/log. The table
// takes the open after the backend's, which can't conflict: the table sees a part of the opens
// the backend's lock sees, and its rules are no stricter.
static fs_err_t file_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    int rec = record_free();
    if (rec < 0)
        return FS_NFILE;
    // A writer for the table: anything that changes the file's contents. For the log readers'
    // rule, as logreaders.c has it: a writer that only appends lets them read on; any other
    // (a rewrite, an emptying) revokes them. A create-only-if-new looks nothing up (new_only,
    // below): it fails on a file that is there, so no reader is revoked by it. (FatFs's own
    // wrap of f_open still revokes them for FA_CREATE_NEW, which the layer doesn't see.)
    bool write = flags & (FS_O_WRITE | FS_O_TRUNC);
    bool yields = flags & (FS_O_WRITE | FS_O_TRUNC);
    bool append_only = (flags & FS_O_APPEND) && !(flags & FS_O_TRUNC);
    bool log = path_is_in_log_dir(path);

    fs_ticket_t ticket = { 0 };
    fs_key_t key = { 0, 0 };
    bool own_lock = backend->own_lock;
    // A create that must be new needs no look: a file there is FS_EXIST from the backend before
    // anything changes, and one not there is open nowhere. Only a full table is refused first,
    // so that nothing is made that the table can't take.
    bool new_only = (flags & (FS_O_CREATE | FS_O_EXCL)) == (FS_O_CREATE | FS_O_EXCL);
    if (new_only && !own_lock && fs_table_in_use() >= FS_TABLE_ENTRIES)
        return FS_NFILE;
    if (!new_only && fs_table_in_use() > 0 && (!own_lock || (log && yields))) {
        fs_err_t err = backend->key_of(path, &key);
        if (err == FS_OK) {
            if (log && yields)
                fs_table_yield(key, !append_only);
            if (!own_lock) {
                err = table_err(fs_table_open(key, write, &ticket));
                if (err != FS_OK)
                    return err;
            }
        } else if (!not_found(err) && !log_lookup_failed()) {
            return err;
        } else if (!own_lock && (flags & FS_O_CREATE) &&
                   fs_table_in_use() >= FS_TABLE_ENTRIES) {
            return FS_NFILE;
        }
    }

    fs_key_t opened;
    fs_err_t err = backend->open(&f->store, path, flags, &opened);
    if (err != FS_OK) {
        fs_table_close(&ticket);
        return err;
    }
    // The backend's key is the file's; key_of() gave the same one for a file that was there.
    // Should a backend ever disagree, the table follows the open's.
    if (!ticket.held || opened.hi != key.hi || opened.lo != key.lo) {
        fs_table_close(&ticket);
        err = table_err(fs_table_open(opened, write, &ticket));
        if (err != FS_OK) {
            backend->close(&f->store, NULL);
            return err;
        }
    }
    record_fill(rec, &f->part, f, who, false);
    f->flags = (uint8_t)flags;
    f->log = log;
    f->key = opened;
    f->ticket = ticket;
    return FS_OK;
}

fs_err_t fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    assert(f && who && path);
    fs_enter();
    follow_card();
    // A handle still open here is closed first. A record for this address whose handle doesn't
    // match it (the memory reused without a close) only goes: its table entry stays until the
    // card changes, as an unclosed FIL's lock slot does in FatFs.
    int old = record_at(f);
    if (old >= 0 && part_open(&f->part, f))
        file_close(f, NULL);
    else if (old >= 0)
        records[old] = (record_t){ 0 };
    f->part = (fs_part_t){ 0 };
    fs_err_t err;
    if (!flags_valid(flags))
        err = FS_INVAL;
    else if ((flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_APPEND)) &&
             !fs_may_change(who, path))
        err = FS_ACCES;
    else if (!backend)
        err = FS_NOCARD;
    else if (!path_ok(path))
        err = FS_INVAL;
    else
        err = file_open(f, who, path, flags);
    fs_leave();
    return err;
}

// The start of every call on an open file handle.
static fs_err_t file_ready(const fs_file_t *f) {
    follow_card();
    return part_open(&f->part, f) ? FS_OK : FS_STALE;
}

fs_err_t fs_read(fs_file_t *f, void *buf, size_t n, size_t *got) {
    *got = 0;
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK && !(f->flags & FS_O_READ))
        err = FS_ACCES;
    if (err == FS_OK && fs_table_revoked(&f->ticket))
        err = FS_REVOKED;
    if (err == FS_OK)
        err = backend->read(&f->store, buf, n, got);
    fs_leave();
    return err;
}

fs_err_t fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put) {
    *put = 0;
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK && !(f->flags & FS_O_WRITE))
        err = FS_ACCES;
    if (err == FS_OK)
        err = backend->write(&f->store, buf, n, put);
    fs_leave();
    return err;
}

fs_err_t fs_seek(fs_file_t *f, uint64_t pos) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK && fs_table_revoked(&f->ticket))
        err = FS_REVOKED;
    if (err == FS_OK)
        err = backend->seek(&f->store, pos);
    fs_leave();
    return err;
}

uint64_t fs_tell(const fs_file_t *f) {
    fs_enter();
    uint64_t v = file_ready(f) == FS_OK ? backend->tell(&f->store) : 0;
    fs_leave();
    return v;
}

uint64_t fs_size(const fs_file_t *f) {
    fs_enter();
    uint64_t v = file_ready(f) == FS_OK ? backend->size(&f->store) : 0;
    fs_leave();
    return v;
}

fs_err_t fs_file_id(const fs_file_t *f, fs_id_t *id) {
    *id = (fs_id_t){ 0, 0 };
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = backend->file_id(&f->store, id);
    fs_leave();
    return err;
}

// Cutting a log file frees what its readers read: they are revoked first (§4.3).
fs_err_t fs_truncate(fs_file_t *f) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK && !(f->flags & FS_O_WRITE))
        err = FS_ACCES;
    if (err == FS_OK) {
        if (f->log)
            fs_table_yield(f->key, true);
        err = backend->truncate(&f->store);
    }
    fs_leave();
    return err;
}

fs_err_t fs_sync(fs_file_t *f) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = backend->sync(&f->store);
    fs_leave();
    return err;
}

// A stale handle's close calls no backend: its card is gone, and the card change dropped its
// record and its place in the table already.
fs_err_t fs_close(fs_file_t *f) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = file_close(f, NULL);
    else
        f->part.cookie = 0;
    fs_leave();
    return err;
}

// The time goes only to a handle opened to write: it passed the write check at its open.
fs_err_t fs_close_at(fs_file_t *f, int64_t mtime) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = file_close(f, (f->flags & FS_O_WRITE) ? &mtime : NULL);
    else
        f->part.cookie = 0;
    fs_leave();
    return err;
}

// --- names and directories ------------------------------------------------------------------

fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    assert(who && path);
    (void)who;                          // no rule limits reading yet: the user model's (§4.1)
    memset(st, 0, sizeof *st);
    fs_enter();
    follow_card();
    fs_err_t err = !backend ? FS_NOCARD : !path_ok(path) ? FS_INVAL : backend->stat(path, st);
    fs_leave();
    return err;
}

static fs_err_t dir_close(fs_dir_t *d) {
    fs_err_t err = backend->closedir(&d->store);
    part_drop(&d->part);
    return err;
}

fs_err_t fs_opendir(fs_dir_t *d, const fs_cred_t *who, const char *path) {
    assert(d && who && path);
    fs_enter();
    follow_card();
    int old = record_at(d);
    if (old >= 0 && part_open(&d->part, d))
        dir_close(d);
    else if (old >= 0)
        records[old] = (record_t){ 0 };
    d->part = (fs_part_t){ 0 };
    fs_err_t err = FS_NOCARD;
    if (backend) {
        int rec = record_free();
        err = rec < 0 ? FS_NFILE : !path_ok(path) ? FS_INVAL : backend->opendir(&d->store, path);
        if (err == FS_OK)
            record_fill(rec, &d->part, d, who, true);
    }
    fs_leave();
    return err;
}

static fs_err_t dir_ready(const fs_dir_t *d) {
    follow_card();
    return part_open(&d->part, d) ? FS_OK : FS_STALE;
}

fs_err_t fs_readdir(fs_dir_t *d, fs_stat_t *st) {
    memset(st, 0, sizeof *st);
    fs_enter();
    fs_err_t err = dir_ready(d);
    if (err == FS_OK)
        err = backend->readdir(&d->store, st);
    fs_leave();
    return err;
}

uint64_t fs_dir_size(const fs_dir_t *d) {
    fs_enter();
    uint64_t v = dir_ready(d) == FS_OK ? backend->dir_size(&d->store) : 0;
    fs_leave();
    return v;
}

fs_err_t fs_dir_id(const fs_dir_t *d, fs_id_t *id) {
    *id = (fs_id_t){ 0, 0 };
    fs_enter();
    fs_err_t err = dir_ready(d);
    if (err == FS_OK)
        err = backend->dir_id(&d->store, id);
    fs_leave();
    return err;
}

uint64_t fs_dir_tell(const fs_dir_t *d) {
    fs_enter();
    uint64_t v = dir_ready(d) == FS_OK ? backend->dir_tell(&d->store) : 0;
    fs_leave();
    return v;
}

fs_err_t fs_dir_seek(fs_dir_t *d, uint64_t pos) {
    fs_enter();
    fs_err_t err = dir_ready(d);
    if (err == FS_OK)
        err = backend->dir_seek(&d->store, pos);
    fs_leave();
    return err;
}

fs_err_t fs_closedir(fs_dir_t *d) {
    fs_enter();
    fs_err_t err = dir_ready(d);
    if (err == FS_OK)
        err = dir_close(d);
    else
        d->part.cookie = 0;
    fs_leave();
    return err;
}

// The start of every call that changes a path: the write check, then a backend to call.
static fs_err_t change_ready(const fs_cred_t *who, const char *path) {
    assert(who && path);
    if (!fs_may_change(who, path))
        return FS_ACCES;
    follow_card();
    return !backend ? FS_NOCARD : path_ok(path) ? FS_OK : FS_INVAL;
}

fs_err_t fs_mkdir(const fs_cred_t *who, const char *path) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK)
        err = backend->mkdir(path);
    fs_leave();
    return err;
}

fs_err_t fs_remove(const fs_cred_t *who, const char *path) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK)
        err = clear_to_change(path, true);
    if (err == FS_OK)
        err = backend->remove(path);
    fs_leave();
    return err;
}

// Both names are checked for open files: the source is moved away from its readers, and an
// existing destination may be replaced (FS_RENAME_REPLACE; else FS_EXIST from the backend). Only
// the source's log readers are revoked, as logreaders.c does.
fs_err_t fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags) {
    assert(to);
    fs_enter();
    fs_err_t err = change_ready(who, from);
    if (err == FS_OK && !fs_may_change(who, to))
        err = FS_ACCES;
    if (err == FS_OK && !path_ok(to))
        err = FS_INVAL;
    if (err == FS_OK && ((flags & ~FS_RENAME_REPLACE) != 0 || (flags && !backend->replace)))
        err = FS_INVAL;
    if (err == FS_OK)
        err = clear_to_change(from, true);
    // The name taken matters only to a replace: a plain rename onto it is FS_EXIST, which the
    // backend says after the source's own answers, as FatFs does.
    if (err == FS_OK && flags)
        err = clear_to_change(to, false);
    if (err == FS_OK)
        err = flags ? backend->replace(from, to) : backend->rename(from, to);
    fs_leave();
    return err;
}

fs_err_t fs_set_times(const fs_cred_t *who, const char *path, int64_t mtime) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK)
        err = backend->set_times(path, mtime);
    fs_leave();
    return err;
}

fs_err_t fs_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK)
        err = backend->set_mode(path, mode);
    fs_leave();
    return err;
}

fs_err_t fs_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK)
        err = backend->set_owner(path, uid, gid);
    fs_leave();
    return err;
}

fs_err_t fs_space(uint64_t *total, uint64_t *free_bytes) {
    *total = *free_bytes = 0;
    fs_enter();
    follow_card();
    fs_err_t err = backend ? backend->space(total, free_bytes) : FS_NOCARD;
    fs_leave();
    return err;
}

// --- the volume (fs_vol.h) -------------------------------------------------------------------

// No backend, or one without the volume calls: as with no card.
static void why_nocard(fs_why_t *why) {
    if (why)
        *why = (fs_why_t){ fs_strerror(FS_NOCARD), 0 };
}

// A mount and an unmount start the card afresh (fs_vol.h): the table and the records go, and
// the card seen is the backend's now, so the next call doesn't forget them again.
static void restart_card(void) {
    forget_all();
    card_seen = backend ? backend->card_id() : 0;
}

fs_mount_t fs_mount(fs_why_t *why, const char **kind, const char **refusal) {
    const char *k = "", *r = "";
    fs_why_t w = { 0 };
    fs_enter();
    fs_mount_t m = FS_MOUNT_FAILED;
    if (backend && backend->mount)
        m = backend->mount(&w, &k, &r);
    if (m == FS_MOUNT_FAILED && !w.words)
        why_nocard(&w);                 // no backend, or one that said nothing
    if (!k)
        k = "";
    if (!r)
        r = "";
    if (kind)
        *kind = k;
    if (refusal)
        *refusal = r;
    if (why)
        *why = w;
    if (m == FS_MOUNTED) {
        unmounted = false;
    } else {
        let_go();
    }
    restart_card();
    fs_leave();
    return m;
}

void fs_unmount(void) {
    fs_enter();
    if (backend && backend->unmount)
        backend->unmount();
    let_go();
    restart_card();
    fs_leave();
}

// Fixed for the backend: no card is read, so no entry pair.
const char *fs_format_kind(void) {
    return backend && backend->kind ? backend->kind : "";
}

size_t fs_format_work(void) {
    return backend ? backend->format_work : 0;
}

// Not under the layer's lock: a reading of the backend's counters, which a call on the other
// core may move meanwhile; a figure to admit by, as heap_free() is.
size_t fs_heap_growth(size_t pool_taken) {
    return backend && backend->heap_growth ? backend->heap_growth(pool_taken) : 0;
}

fs_err_t fs_format(void *work, size_t work_len, fs_why_t *why) {
    fs_enter();
    fs_err_t err = FS_NOCARD;
    if (backend && backend->format)
        err = backend->format(work, work_len, why);
    else
        why_nocard(why);
    let_go();                           // until it is mounted
    restart_card();                     // whatever was open was on the old volume
    fs_leave();
    return err;
}

fs_err_t fs_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    memset(v, 0, sizeof(*v));
    fs_enter();
    follow_card();
    fs_err_t err = FS_NOCARD;
    if (backend && backend->volume)
        err = backend->volume(v, flags, why);
    else
        why_nocard(why);
    fs_leave();
    return err;
}

void fs_no_card(fs_why_t *why) {
    if (!why)
        return;
    if (backend && backend->no_card.words)
        *why = backend->no_card;
    else
        why_nocard(why);
}

void fs_card_event(fs_card_event_t e) {
    fs_enter();
    if (backend && backend->card_event)
        backend->card_event(e);
    fs_leave();
}

fs_err_t fs_sync_all(void) {
    fs_enter();
    follow_card();
    fs_err_t err = unmounted || !backend ? FS_NOCARD
                   : backend->sync_all ? backend->sync_all() : FS_OK;
    fs_leave();
    return err;
}

fs_err_t fs_background(bool *more) {
    *more = false;
    fs_enter();
    follow_card();
    fs_err_t err = backend && backend->background ? backend->background(more) : FS_OK;
    fs_leave();
    return err;
}

fs_card_t fs_card_id(void) {
    fs_enter();
    follow_card();
    fs_card_t id = unmounted ? 0 : card_seen;
    fs_leave();
    return id;
}

fs_card_t fs_card_last(void) {
    fs_enter();
    follow_card();
    fs_card_t id = unmounted ? last_mounted : card_seen;
    fs_leave();
    return id;
}

// The one place a record's handle pointer is followed: the owner's jobs are stopped, and their
// memory is freed only after this returns (§4.6 rule 4). A handle that no longer carries its
// record's cookie (reused for another open without a close, which fs_open() handles) is only
// forgotten.
void fs_close_owner(uint8_t owner) {
    fs_enter();
    follow_card();
    for (int i = 0; i < FS_HANDLES; i++) {
        record_t *r = &records[i];
        if (!r->cookie || r->owner != owner)
            continue;
        if (r->dir) {
            fs_dir_t *d = r->handle;
            if (part_open(&d->part, d))
                dir_close(d);
        } else {
            fs_file_t *f = r->handle;
            if (part_open(&f->part, f))
                file_close(f, NULL);
        }
        *r = (record_t){ 0 };
    }
    fs_leave();
}

// --- errors ---------------------------------------------------------------------------------

// The words are those the file commands gave for FatFs's results before the layer (#1198 took
// out the FatFs wording): for the causes FR_DENIED hid, the words its look at the card gave, and
// for FS_NOMEM and FS_STALE, FatFs's own text. FS_NOTDIR and FS_NAMETOOLONG were new (§4.2: "a
// name too long says so").
static const char *const words[] = {
    [FS_OK] = "Succeeded",
    [FS_NOENT] = "no such file",
    [FS_NOPATH] = "no such directory",
    [FS_EXIST] = "already exists",
    [FS_NOTDIR] = "not a directory",
    [FS_ISDIR] = "is a directory",
    [FS_NOTEMPTY] = "directory not empty",
    [FS_ACCES] = "read-only",
    [FS_BUSY] = "in use by another command",
    [FS_NOSPC] = "the card is full",
    [FS_NFILE] = "too many files open at once",
    [FS_NAMETOOLONG] = "name too long",
    [FS_INVAL] = "invalid name",
    [FS_IO] = "the card failed a read or write (sd shows the counts)",
    [FS_NOMEM] = "not enough memory for the file system",
    [FS_NOCARD] = "card not ready",
    [FS_STALE] = "The file/directory object is invalid",
    [FS_REVOKED] = "the log file was rotated: open it again",
    [FS_CORRUPT] = "the file system is damaged (sd check looks)",
    [FS_ROFS] = "the card is read-only after an error: sd unmount, then sd mount",
};

const char *fs_strerror(fs_err_t err) {
    if ((unsigned)err < sizeof words / sizeof words[0] && words[err])
        return words[err];
    return "Unknown";
}
