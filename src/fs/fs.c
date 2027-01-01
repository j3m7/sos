// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer (fs.h; docs/design/ext4.md §4). What it adds to a backend:
//   - the one comparison of the access test (fs_access_ok(), permissions.md §3): the backends
//     run it in their own walks, since each holds the directories' owners and modes there;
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
#include <sys/time.h>

#include "files/path.h"
#include "fs/fs_backend.h"
#include "fs/fs_table.h"

_Static_assert(sizeof(fs_stat_t) == 296, "fs_stat_t is 296 bytes (ext4.md §4.1)");
_Static_assert(FS_HANDLES <= UINT8_MAX, "a record index fits fs_part_t.rec");

const fs_cred_t FS_ROOT = { .flags = FS_CRED_ROOT, .owner = FS_OWNER_CORE0 };
// The unprivileged credential: "nobody", the uid 65534 (users.md §7). No flag, whoever asks
// with it; privilege is the flag, never the uid.
const fs_cred_t FS_USER = { .uid = FS_UID_NOBODY, .gid = FS_UID_NOBODY, .owner = FS_OWNER_CORE0 };
const fs_cred_t FS_SYSTEM = { .flags = FS_CRED_SYSTEM, .owner = FS_OWNER_CORE0 };

// The layer's own record of an open handle (§4.6 rule 4). The handle points back at it by
// index and cookie; the record points at the handle only so that fs_close_owner() can close it and
// a change can take the file from it (take_readers()), and nothing else follows that pointer: a caller that drops a handle on a stale card leaves a
// record that the card change has already dropped. Handles are never linked to each other.
typedef struct {
    void *handle;                       // the caller's fs_file_t or fs_dir_t
    uint32_t cookie;                    // 0: the record is free
    fs_card_t card;
    uint16_t uid;                       // whose open it was, and whether an ordinary user's:
    bool ordinary;                      //   who goes first (may_take())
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
// Whose the card is (fs_set_card_owners()), for the card `owners_card` alone: 0 is none.
static fs_owners_t owners;
static fs_card_t owners_card;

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
// included. The way out is also where the backend gives back what it took for the call alone.
// That mutex is per call: a caller that looks at a name and changes it in the next call of the
// same pass (files/extract.c: dir_still(), far_still(), narrow_existing()) counts on nothing
// else calling the layer between the two, which holds while only core 0's loop calls it.
static inline void fs_enter(void) {
}

static inline void fs_leave(void) {
    if (backend && backend->call_done)
        backend->call_done();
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
// backend's answer depends on the time alone (no card, no state).
bool fs_time_ok(int64_t mtime) {
    return backend && backend->time_ok && backend->time_ok(mtime);
}

fs_time_t fs_now(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (fs_time_t){ .sec = tv.tv_sec, .nsec = (uint32_t)tv.tv_usec * 1000 };
}

static int record_free(void) {
    for (int i = 0; i < FS_HANDLES; i++)
        if (!records[i].cookie)
            return i;
    return -1;
}

static unsigned records_used(void) {
    unsigned n = 0;
    for (int i = 0; i < FS_HANDLES; i++)
        n += records[i].cookie != 0;
    return n;
}

// Whether `who` may take another handle: the last FS_ROOT_HANDLES are root's and the system's
// (permissions.md §11).
static bool handle_room(const fs_cred_t *who) {
    return fs_cred_is_root(who) || records_used() < FS_HANDLES - FS_ROOT_HANDLES;
}

static void record_fill(int i, fs_part_t *part, void *handle, const fs_cred_t *who, bool dir) {
    if (++cookies == 0)
        cookies = 1;
    records[i] = (record_t){ .handle = handle, .cookie = cookies, .card = card_seen,
                             .uid = who->uid, .ordinary = !fs_cred_is_root(who),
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

bool fs_cred_is_root(const fs_cred_t *who) {
    return (who->flags & (FS_CRED_ROOT | FS_CRED_SYSTEM)) != 0;
}

// Whether `who` is in the group `gid` (docs/design/groups.md §3.1): its own gid, then the groups
// it carries. Gid 0 is root's and nobody's group: it matches no one (a credential with uid 0 and
// no flag is in no group of root's). The loop is bounded by the count, itself clamped to the
// array: a slot past the count is never read, so a zeroed credential matches nothing.
static bool in_group(const fs_cred_t *who, uint16_t gid) {
    if (gid == 0)
        return false;
    if (who->gid == gid)
        return true;
    unsigned n = who->ngroups < FS_CRED_GROUPS_MAX ? who->ngroups : FS_CRED_GROUPS_MAX;
    for (unsigned i = 0; i < n; i++)
        if (who->groups[i] == gid)
            return true;
    return false;
}

// The class of the access test: the owner's bits, else the group's, else everyone else's (§3).
bool fs_access_ok(const fs_cred_t *who, uint16_t uid, uint16_t gid, unsigned mode, bool dir,
                  unsigned want) {
    if (!who)
        return true;
    if (fs_cred_is_root(who))
        return !(want & FS_ACC_X) || dir || (mode & 0111) != 0;
    // Root's number is root's flag's alone: a credential with uid 0 and no flag owns nothing of
    // root's and is in no group of its (a user's uid is never 0; this is for one built by mistake).
    unsigned bits = (who->uid == uid && uid != 0) ? mode >> 6
                    : in_group(who, gid)          ? mode >> 3
                                                  : mode;
    return ((bits & 7u) & want) == want;
}

bool fs_sticky_ok(const fs_cred_t *who, uint16_t dir_uid, unsigned dir_mode, uint16_t entry_uid) {
    if (!who || !(dir_mode & FS_MODE_STICKY) || fs_cred_is_root(who))
        return true;
    return (who->uid == entry_uid && entry_uid != 0) || (who->uid == dir_uid && dir_uid != 0);
}

// The card seen last (follow_card() first, where the card mounted now must decide).
static fs_owners_t owners_seen(void) {
    return !unmounted && owners_card && owners_card == card_seen ? owners : FS_OWNERS_UNSET;
}

static bool not_adopted(fs_owners_t o) {
    return o == FS_OWNERS_NONE || o == FS_OWNERS_OTHER;
}

fs_owners_t fs_card_owners(void) {
    fs_enter();
    follow_card();
    fs_owners_t o = owners_seen();
    fs_leave();
    return o;
}

bool fs_card_not_adopted(void) {
    return not_adopted(fs_card_owners());
}

// The refusal on a card that isn't adopted (permissions.md §6): every ordinary credential, on
// every path. Asked after follow_card(), so it is the card mounted now that decides.
static bool card_refuses(const fs_cred_t *who) {
    return !fs_cred_is_root(who) && not_adopted(owners_seen());
}

// --- room kept for root (permissions.md §11) -------------------------------------------------

// The reserve: the larger of FS_RESERVE_FLOOR and 1% of the card, and the same share of its
// inodes. An ordinary credential's write or create that would leave less is FS_NOSPC; root, the
// system and the log go on. A card under four times the floor (a test's) keeps none: the reserve
// would be most of it.
static uint64_t reserve_floor = FS_RESERVE_FLOOR;

// The room as last read from the backend, and what has been used since by calls this layer saw
// (every credential's, so it follows root's writes too). It is read again when the estimate gets
// within twice the reserve of the line, after FS_ROOM_DRIFT_BYTES written or FS_ROOM_DRIFT_INODES
// made, and for a new card: so the cache can lag only on the safe side, never refusing a write
// that fits.
#define FS_ROOM_DRIFT_BYTES  (1u << 20)
#define FS_ROOM_DRIFT_INODES 64u
#define FS_MKDIR_BYTES       4096u           // what a directory takes, for the check
static struct {
    bool valid;
    fs_card_t card;
    fs_room_t r;
    uint64_t drift_bytes;
    uint32_t drift_inodes;
} room;

static uint64_t reserve_bytes(void) {
    uint64_t total = room.r.total;
    if (total < 4 * reserve_floor)
        return 0;
    return total / 100 > reserve_floor ? total / 100 : reserve_floor;
}

// The same share of the inodes, rounded up.
static uint64_t reserve_inodes(uint64_t rb) {
    uint64_t t = room.r.total >> 10;
    return t ? ((uint64_t)room.r.inodes * (rb >> 10) + t - 1) / t : 0;
}

static void room_refresh(void) {
    room.valid = backend && backend->room && backend->room(&room.r) == FS_OK;
    room.card = card_seen;
    room.drift_bytes = 0;
    room.drift_inodes = 0;
}

// What calls used since the last read. Every write counts as the blocks it touches, at least one,
// so many small or sparse writes can't hide from the cache what they take.
static void room_used(uint64_t bytes, uint32_t inodes) {
    if (room.valid && room.card == card_seen) {
        room.drift_bytes += (bytes + 4095) & ~(uint64_t)4095;
        room.drift_inodes += inodes;
    }
}

// Whether `bytes` more, and `inodes` more, would leave less than the reserve. False where the
// backend can't say or the card keeps none.
static bool room_short(uint64_t bytes, uint32_t inodes) {
    if (!backend || !backend->room)
        return false;
    if (!room.valid || room.card != card_seen) {
        room_refresh();
    } else {
        uint64_t rb = reserve_bytes();
        uint64_t free_b = room.r.free_bytes > room.drift_bytes ? room.r.free_bytes - room.drift_bytes : 0;
        uint64_t free_i = room.r.free_inodes > room.drift_inodes ? room.r.free_inodes - room.drift_inodes : 0;
        if (free_b < 2 * rb + bytes || free_i < 2 * reserve_inodes(rb) + inodes ||
            room.drift_bytes >= FS_ROOM_DRIFT_BYTES || room.drift_inodes >= FS_ROOM_DRIFT_INODES)
            room_refresh();
    }
    if (!room.valid)
        return false;
    uint64_t rb = reserve_bytes();
    if (!rb)
        return false;
    uint64_t free_b = room.r.free_bytes > room.drift_bytes ? room.r.free_bytes - room.drift_bytes : 0;
    uint64_t free_i = room.r.free_inodes > room.drift_inodes ? room.r.free_inodes - room.drift_inodes : 0;
    return free_b < rb + bytes || (inodes && free_i < reserve_inodes(rb) + inodes);
}

void fs_reserve_floor(uint64_t bytes) {
    reserve_floor = bytes ? bytes : FS_RESERVE_FLOOR;
    room.valid = false;
}

static bool ordinary(const fs_cred_t *who) {
    return !fs_cred_is_root(who);
}

// Root and the system make as uid 0, never as whatever uid their credential carries.
fs_owner_t fs_made_owner(const fs_cred_t *who, bool dir, unsigned flags) {
    bool root = fs_cred_is_root(who);
    unsigned mode = (flags & FS_O_PRIVATE) ? (dir ? FS_MODE_DIR_PRIVATE : FS_MODE_FILE_PRIVATE)
                                           : (dir ? FS_MODE_DIR : FS_MODE_FILE);
    return (fs_owner_t){ .uid = root ? 0 : who->uid, .gid = root ? 0 : who->gid,
                         .mode = (uint16_t)(mode & ~FS_UMASK) };
}

static fs_err_t table_err(fs_table_result_t r) {
    return r == FS_TABLE_OK ? FS_OK : r == FS_TABLE_BUSY ? FS_BUSY : FS_NFILE;
}

// FS_NOTDIR too: a file on the way (FatFs said FS_NOPATH for it).
static bool not_found(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

// The layer's one stat buffer, 296 bytes off the stack, as every call here runs whole on core 0:
// the file's owner and kind from the backend for a call only its owner and root may make
// (permissions.md §4), and fs_take_mode()'s looks at its two names.
static fs_stat_t owned_st;

// Whether `who` is root or the owner of what owned_st was read from.
static bool owner_is(const fs_cred_t *who) {
    return fs_cred_is_root(who) || (owned_st.uid == who->uid && who->uid != 0);
}

static fs_err_t owner_test(const fs_cred_t *who, const char *path) {
    fs_err_t err = backend->stat(who, path, &owned_st);
    if (err == FS_OK && !owner_is(who))
        err = FS_ACCES;
    return err;
}

// --- who goes first (§4.3): a change by root, the system or the file's owner goes ahead while
// other ordinary users read the file. Their handles are revoked: the next read says FS_REVOKED.

// Whether the reader of record `i` holds `key` open and gives way to `who`, who is known to be
// root, the system or the file's owner. Root's and the system's readers never do, nor do the
// owner's own to the owner.
static bool gives_way(int i, const fs_cred_t *who, fs_key_t key) {
    const record_t *r = &records[i];
    if (!r->cookie || r->dir || !r->ordinary || (!fs_cred_is_root(who) && r->uid == who->uid))
        return false;
    const fs_file_t *f = r->handle;
    return part_open(&f->part, f) && f->ticket.held && !f->ticket.write && !f->ticket.yields &&
           f->key.hi == key.hi && f->key.lo == key.lo && !fs_table_revoked(&f->ticket);
}

// Whether `who`, whose right to make the change was tested, may take the file from everyone who
// has it open: FS_OK, else FS_BUSY, or FS_ROFS where the change can't be made anyway. Changes
// nothing.
static fs_err_t may_take(const fs_cred_t *who, const char *path, fs_key_t key) {
    if (backend->read_only && backend->read_only())
        return FS_ROFS;
    if (fs_table_written(key))
        return FS_BUSY;
    unsigned n = fs_table_readers(key);
    if (n == 0)
        return FS_OK;
    for (int i = 0; i < FS_HANDLES; i++)
        n -= gives_way(i, who, key);
    if (n != 0)
        return FS_BUSY;
    // The owner's lookup last: it may cost a card read, and only an ordinary user needs it.
    return fs_cred_is_root(who) || owner_test(who, path) == FS_OK ? FS_OK : FS_BUSY;
}

// A change clear_to_change() let through: the file, and its size as a reader who gives way sees it.
typedef struct {
    fs_key_t key;
    bool read;                          // such a reader has it open
    uint64_t size;
} changing_t;

static bool reader_size(const fs_cred_t *who, fs_key_t key, uint64_t *size) {
    for (int i = 0; i < FS_HANDLES; i++)
        if (gives_way(i, who, key)) {
            *size = backend->size(&((fs_file_t *)records[i].handle)->store);
            return true;
        }
    return false;
}

static void take_readers(const fs_cred_t *who, fs_key_t key) {
    for (int i = 0; i < FS_HANDLES; i++)
        if (gives_way(i, who, key))
            fs_table_take(&((fs_file_t *)records[i].handle)->ticket);
}

// A change that clear_to_change() let through was made: only now do the readers lose the file, so
// that a refused one interrupts nobody. After FS_IO nobody knows how far it got. A remove or a
// replace of a long file cuts it in steps and may fail after some of them: then the file is shorter,
// and its readers must not take that for its end.
static void changed(const fs_cred_t *who, const changing_t *c, fs_err_t err) {
    uint64_t now;
    if (c->read && (err == FS_OK || err == FS_IO ||
                    (reader_size(who, c->key, &now) && now != c->size)))
        take_readers(who, c->key);
}

// Before a remove of `path`, a rename that replaces it or its chown (§4.3), when the table has files in it
// (with nothing open there is nothing to find, and key_of() costs a lookup):
//   - with `yield` (a remove) and `path` in /sys/log, the file's readers are revoked, as
//     logreaders.c did;
//   - `moved`, if given, is the file a rename puts there: onto itself nothing changes, and nobody is asked;
//   - a file still open is FS_BUSY, unless all who have it open give way to `who` (may_take());
//     the caller tells changed() how the change went, with the *c given here;
//   - else its yielding readers (FS_O_YIELD) are revoked.
// A name that isn't there passes, for the backend to say so; any other failure of the lookup
// stops the call, since a busy file might go unseen.
static fs_err_t clear_to_change(const fs_cred_t *who, const char *path, unsigned want,
                                bool yield, const fs_key_t *moved, changing_t *c) {
    *c = (changing_t){ 0 };
    if (fs_table_in_use() == 0)
        return FS_OK;
    bool log = yield && path_is_in_log_dir(path);
    fs_key_t key;
    fs_err_t err = backend->key_of(who, path, want, &key);
    if (not_found(err))
        return FS_OK;
    if (err != FS_OK)
        return err;
    if (moved && moved->hi == key.hi && moved->lo == key.lo)
        return FS_OK;
    if (log)
        fs_table_yield(key, true);
    if (fs_table_busy(key)) {
        err = may_take(who, path, key);
        if (err != FS_OK)
            return err;
    }
    fs_table_give_way(key);
    c->key = key;
    c->read = reader_size(who, key, &c->size);
    return FS_OK;
}

// Before a rename of `path` (§4.3), looked up as above. Its readers read on, whoever they are: a handle
// knows its file, not the name. A file open to write is FS_BUSY. One in /sys/log is taken from its
// readers, as logreaders.c did: a rotation is where they are to open the name again. *key is the
// file's, zeros when it wasn't looked up.
static fs_err_t clear_to_move(const fs_cred_t *who, const char *path, fs_key_t *key) {
    *key = (fs_key_t){ 0, 0 };
    if (fs_table_in_use() == 0)
        return FS_OK;
    fs_err_t err = backend->key_of(who, path, FS_WANT_MOVE_FROM, key);
    if (err != FS_OK) {
        *key = (fs_key_t){ 0, 0 };
        return not_found(err) ? FS_OK : err;
    }
    if (path_is_in_log_dir(path))
        fs_table_yield(*key, true);
    return fs_table_written(*key) ? may_take(who, path, *key) : FS_OK;
}

// The path every backend refuses alike (ext4.md §15, decision 25): one not absolute. Every byte
// but '/' and the NUL is a name's, as on Linux (#1426).
static bool path_ok(const char *path) {
    return *path == '/';
}

static bool flags_valid(unsigned flags) {
    if (flags & ~(FS_O_READ | FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_TRUNC | FS_O_APPEND |
                  FS_O_PRIVATE | FS_O_EXEC | FS_O_YIELD))
        return false;
    if ((flags & FS_O_YIELD) && flags != (FS_O_READ | FS_O_YIELD))
        return false;
    // To run is to read: nothing that writes, creates or empties comes with it.
    if ((flags & FS_O_EXEC) && (!(flags & FS_O_READ) ||
        (flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_APPEND | FS_O_EXCL | FS_O_PRIVATE))))
        return false;
    if (!(flags & (FS_O_READ | FS_O_WRITE)))
        return false;
    if ((flags & (FS_O_EXCL | FS_O_TRUNC)) && !(flags & FS_O_CREATE))
        return false;
    return (flags & (FS_O_EXCL | FS_O_TRUNC)) != (FS_O_EXCL | FS_O_TRUNC);
}

// --- files ----------------------------------------------------------------------------------

static fs_err_t file_close(fs_file_t *f, const fs_time_t *mtime, unsigned mode) {
    fs_err_t err = backend->close(&f->store, mtime, mode);
    fs_table_close(&f->ticket);
    part_drop(&f->part);
    return err;
}

static fs_err_t table_open(fs_key_t key, unsigned flags, bool write, fs_ticket_t *t,
                           unsigned within) {
    return table_err((flags & FS_O_YIELD) ? fs_table_open_yielding(key, t, within)
                                          : fs_table_open_within(key, write, t, within));
}

// The open, in an order that changes nothing on a refusal: no file is created or emptied for an
// open the table then refuses.
//   1. A record for the handle, or FS_NFILE.
//   2. When the table has files in it, the file's key from its path: the log's readers give way
//      to a writer, as other users' do to root and the owner (may_take()), then the table takes
//      the open or refuses it (FS_BUSY, FS_NFILE), all before
//      the backend opens, creates or truncates. A file not there yet can't conflict; with the
//      table full it is refused here, before it is created.
//   3. The backend opens, and gives the key. With the table empty, step 2 was skipped (nothing
//      to conflict with, and key_of() costs a lookup): the table takes the open now and can't
//      refuse it.
static fs_err_t file_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    int rec = record_free();
    if (rec < 0 || !handle_room(who))
        return FS_NFILE;
    // The table's last FS_ROOT_FILES entries, as the handles' last, are root's and the system's.
    unsigned within = ordinary(who) ? FS_TABLE_ENTRIES - FS_ROOT_FILES : FS_TABLE_ENTRIES;
    // A writer for the table: anything that changes the file's contents. For the log readers'
    // rule, as logreaders.c had it: a writer that only appends lets them read on; any other
    // (a rewrite, an emptying) revokes them. A create-only-if-new looks nothing up (new_only,
    // below): it fails on a file that is there, so no reader is revoked by it.
    bool write = flags & (FS_O_WRITE | FS_O_TRUNC);
    bool yields = flags & (FS_O_WRITE | FS_O_TRUNC);
    bool append_only = (flags & FS_O_APPEND) && !(flags & FS_O_TRUNC);
    bool log = path_is_in_log_dir(path);

    fs_ticket_t ticket = { 0 };
    fs_key_t key = { 0, 0 };
    // A create that must be new needs no look: a file there is FS_EXIST from the backend before
    // anything changes, and one not there is open nowhere. Only a full table is refused first,
    // so that nothing is made that the table can't take.
    bool new_only = (flags & (FS_O_CREATE | FS_O_EXCL)) == (FS_O_CREATE | FS_O_EXCL);
    if (new_only && fs_table_in_use() >= within)
        return FS_NFILE;
    if (!new_only && fs_table_in_use() > 0) {
        fs_err_t err = backend->key_of(who, path, flags, &key);
        if (err == FS_OK) {
            // Emptying a long file gives the name a new file (ext4.md §5.2), which needs an entry
            // of its own while others still hold the old one's. With none to have, the open is
            // refused here, before the content goes; a short file's too, as its length isn't known.
            // A log's readers are revoked below, whoever they are: asked before that.
            if ((flags & FS_O_TRUNC) && fs_table_in_use() >= within && fs_table_held(key) &&
                !fs_table_written(key) &&
                (log || !fs_table_busy(key) || may_take(who, path, key) == FS_OK))
                return FS_NFILE;
            if (log && yields)
                fs_table_yield(key, !append_only);
            err = table_open(key, flags, write, &ticket, within);
            // Here the readers lose the file before the backend's open, which may empty it.
            if (err == FS_BUSY && write) {
                err = may_take(who, path, key);
                if (err == FS_OK) {
                    take_readers(who, key);
                    err = table_open(key, flags, write, &ticket, within);
                }
            }
            if (err != FS_OK)
                return err;
        } else if (!not_found(err)) {
            return err;
        } else if ((flags & FS_O_CREATE) && fs_table_in_use() >= within) {
            return FS_NFILE;
        }
    }

    // A create under an ordinary credential needs room: a file that is there is opened as ever,
    // so the lookup is made only on a card that is short (permissions.md §11).
    if ((flags & FS_O_CREATE) && ordinary(who) && room_short(1, 1)) {
        fs_key_t there;
        if (not_found(backend->key_of(who, path, FS_WANT_NONE, &there)))
            return FS_NOSPC;
    }

    fs_key_t opened;
    fs_err_t err = backend->open(&f->store, who, path, flags, &opened);
    if (err != FS_OK) {
        fs_table_close(&ticket);
        return err;
    }
    // The backend's key is the file's; key_of() gave the same one for a file that was there.
    // Should a backend ever disagree, the table follows the open's.
    if (!ticket.held || opened.hi != key.hi || opened.lo != key.lo) {
        fs_table_close(&ticket);
        err = table_open(opened, flags, write, &ticket, within);
        if (err != FS_OK) {
            backend->close(&f->store, NULL, FS_CLOSE_KEEPS_MODE);
            return err;
        }
    }
    record_fill(rec, &f->part, f, who, false);
    if (flags & FS_O_CREATE)
        room_used(0, 1);                // a file made, or one opened that was there: counted
    f->flags = (uint8_t)flags;
    f->ordinary = ordinary(who);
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
    // card changes.
    int old = record_at(f);
    if (old >= 0 && part_open(&f->part, f))
        file_close(f, NULL, FS_CLOSE_KEEPS_MODE);
    else if (old >= 0)
        records[old] = (record_t){ 0 };
    f->part = (fs_part_t){ 0 };
    fs_err_t err;
    if (!flags_valid(flags))
        err = FS_INVAL;
    else if (card_refuses(who))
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
    // An ordinary handle's write that would leave less than the reserve (§11); `fs_write()` has
    // no credential, so the handle kept the bit from its open.
    if (err == FS_OK && f->ordinary && n && room_short(n, 0))
        err = FS_NOSPC;
    if (err == FS_OK) {
        err = backend->write(&f->store, buf, n, put);
        room_used(*put, 0);
    }
    fs_leave();
    return err;
}

fs_err_t fs_seek(fs_file_t *f, uint64_t pos) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK && fs_table_revoked(&f->ticket))
        err = FS_REVOKED;
    // A seek past the end of a handle open to write fills the gap with zeros (ext4: real blocks),
    // so it takes room as a write of the gap does (permissions.md §11).
    uint64_t size = err == FS_OK ? backend->size(&f->store) : 0;
    if (err == FS_OK && f->ordinary && (f->flags & FS_O_WRITE) && pos > size &&
        room_short(pos - size, 0))
        err = FS_NOSPC;
    if (err == FS_OK) {
        err = backend->seek(&f->store, pos);
        uint64_t now = backend->size(&f->store);
        if (err == FS_OK && now > size)
            room_used(now - size, 0);
    }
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

fs_err_t fs_fstat(const fs_file_t *f, fs_stat_t *st) {
    memset(st, 0, sizeof *st);
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK && fs_table_revoked(&f->ticket))
        err = FS_REVOKED;
    if (err == FS_OK)
        err = backend->fstat(&f->store, st);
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

// Why fs_close_as() and fs_set_open() give the open file no mode and no date (`mode` 0: only a date), or FS_OK: fs_set_mode()'s rules (permissions.md
// §3, and §6's for a card that isn't adopted), with the owner read from the open file, so no
// name is looked up. In a frame of its own: what it needs is not held across the close.
static __attribute__((noinline)) fs_err_t mode_refused(const fs_file_t *f, const fs_cred_t *who,
                                                       unsigned mode) {
    if (!(f->flags & FS_O_WRITE) || card_refuses(who))
        return FS_ACCES;
    if (mode > 07777)
        return FS_INVAL;
    memset(&owned_st, 0, sizeof owned_st);
    fs_err_t err = backend->fstat(&f->store, &owned_st);
    return err != FS_OK ? err : owner_is(who) ? FS_OK : FS_ACCES;
}

fs_err_t fs_set_open(fs_file_t *f, const fs_cred_t *who, const fs_time_t *mtime, const unsigned *mode) {
    assert(who);
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = mode_refused(f, who, mode ? *mode : 0);
    if (err == FS_OK)
        err = backend->set_open(&f->store, mtime, mode ? *mode & ~(FS_MODE_SETID | FS_MODE_STICKY) : FS_CLOSE_KEEPS_MODE);
    fs_leave();
    return err;
}

// A stale handle's close calls no backend: its card is gone, and the card change dropped its
// record and its place in the table already.
fs_err_t fs_close(fs_file_t *f) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = file_close(f, NULL, FS_CLOSE_KEEPS_MODE);
    else
        f->part.cookie = 0;
    fs_leave();
    return err;
}

// The time goes only to a handle opened to write: it passed the write check at its open.
fs_err_t fs_close_at(fs_file_t *f, fs_time_t mtime) {
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err == FS_OK)
        err = file_close(f, (f->flags & FS_O_WRITE) ? &mtime : NULL, FS_CLOSE_KEEPS_MODE);
    else
        f->part.cookie = 0;
    fs_leave();
    return err;
}

// Everything that refuses the mode is asked before the close; then the close is fs_close_at()'s
// and the refusal is what the call returns. The mode goes with the time in the backend's one
// change to the file.
fs_err_t fs_close_as(fs_file_t *f, const fs_cred_t *who, const fs_time_t *mtime, unsigned mode) {
    assert(who);
    fs_enter();
    fs_err_t err = file_ready(f);
    if (err != FS_OK) {
        f->part.cookie = 0;
        fs_leave();
        return err;
    }
    fs_err_t refused = mode_refused(f, who, mode);
    mode = refused == FS_OK ? mode & ~(FS_MODE_SETID | FS_MODE_STICKY) : FS_CLOSE_KEEPS_MODE;
    err = file_close(f, (f->flags & FS_O_WRITE) ? mtime : NULL, mode);
    fs_leave();
    return refused != FS_OK ? refused : err;
}

// --- names and directories ------------------------------------------------------------------

fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    assert(who && path);
    memset(st, 0, sizeof *st);
    fs_enter();
    follow_card();
    // Nothing beyond the way there (execute on the directories, in the backend's walk, §4), and a
    // card that isn't adopted.
    fs_err_t err = card_refuses(who) ? FS_ACCES : !backend ? FS_NOCARD : !path_ok(path) ? FS_INVAL : backend->stat(who, path, st);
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
        err = rec < 0 || !handle_room(who) ? FS_NFILE
              : card_refuses(who)  ? FS_ACCES
              : !path_ok(path)     ? FS_INVAL
                                   : backend->opendir(&d->store, who, path);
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

static fs_err_t next_entry(fs_dir_t *d, fs_stat_t *st, bool names) {
    memset(st, 0, sizeof *st);
    fs_enter();
    fs_err_t err = dir_ready(d);
    // An entry whose name no path spells is skipped, though the backend should have (the end of a
    // listing is an empty name, so an empty one isn't an entry either).
    for (bool more = err == FS_OK; more;) {
        err = backend->readdir(&d->store, st, names);
        more = err == FS_OK && st->name[0] && !fs_name_listable(st->name);
    }
    fs_leave();
    return err;
}

fs_err_t fs_readdir(fs_dir_t *d, fs_stat_t *st) {
    return next_entry(d, st, false);
}

fs_err_t fs_readdir_name(fs_dir_t *d, fs_stat_t *st) {
    return next_entry(d, st, true);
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

// The start of every call that changes a path: the card, then a backend to call.
static fs_err_t change_ready(const fs_cred_t *who, const char *path) {
    assert(who && path);
    follow_card();
    if (card_refuses(who))
        return FS_ACCES;
    return !backend ? FS_NOCARD : path_ok(path) ? FS_OK : FS_INVAL;
}

fs_err_t fs_mkdir(const fs_cred_t *who, const char *path) {
    return fs_mkdir_flags(who, path, 0);
}

fs_err_t fs_mkdir_flags(const fs_cred_t *who, const char *path, unsigned flags) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK && (flags & ~FS_O_PRIVATE))
        err = FS_INVAL;
    if (err == FS_OK && ordinary(who) && room_short(FS_MKDIR_BYTES, 1))
        err = FS_NOSPC;
    if (err == FS_OK) {
        err = backend->mkdir(who, path, flags);
        if (err == FS_OK)
            room_used(FS_MKDIR_BYTES, 1);
    }
    fs_leave();
    return err;
}

fs_err_t fs_remove(const fs_cred_t *who, const char *path) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    changing_t c;
    if (err == FS_OK)
        err = clear_to_change(who, path, FS_WANT_REMOVE, true, NULL, &c);
    if (err == FS_OK) {
        err = backend->remove(who, path);
        changed(who, &c, err);
    }
    fs_leave();
    return err;
}

// Both names are checked for open files: the source may be open to read (clear_to_move()), and an
// existing destination may be replaced (FS_RENAME_REPLACE; else FS_EXIST from the backend).
fs_err_t fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags) {
    assert(to);
    fs_enter();
    fs_err_t err = change_ready(who, from);
    fs_key_t source;
    changing_t over;
    if (err == FS_OK && !path_ok(to))
        err = FS_INVAL;
    if (err == FS_OK && ((flags & ~FS_RENAME_REPLACE) != 0 || (flags && !backend->replace)))
        err = FS_INVAL;
    if (err == FS_OK)
        err = clear_to_move(who, from, &source);
    // The name taken matters only to a replace: a plain rename onto it is FS_EXIST, which the
    // backend says after the source's own answers, as FatFs did.
    if (err == FS_OK && flags)
        err = clear_to_change(who, to, FS_WANT_MOVE_TO, false, &source, &over);
    if (err == FS_OK) {
        err = flags ? backend->replace(who, from, to) : backend->rename(who, from, to);
        if (flags)
            changed(who, &over, err);
    }
    fs_leave();
    return err;
}

fs_err_t fs_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK)
        err = owner_test(who, path);
    if (err == FS_OK)
        err = backend->set_times(who, path, mtime);
    fs_leave();
    return err;
}

// A mode is its owner's to change, and root's (permissions.md §3).
fs_err_t fs_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    if (err == FS_OK && mode > 07777)
        err = FS_INVAL;
    if (err == FS_OK)
        err = owner_test(who, path);
    if (err == FS_OK) {
        mode &= ~FS_MODE_SETID;
        if (owned_st.kind != FS_KIND_DIR)
            mode &= ~FS_MODE_STICKY;
        err = backend->set_mode(who, path, mode);
    }
    fs_leave();
    return err;
}

fs_err_t fs_take_mode(const fs_cred_t *who, const char *path, const char *dest, unsigned fresh) {
    // Only a regular file takes a mode or an owner here: nothing else is a `.part` or a `.new`.
    // Nothing of this look is kept: the next one fills the buffer again.
    fs_err_t made = fs_stat(who, path, &owned_st);
    if (made != FS_OK)
        return made;
    if (owned_st.kind != FS_KIND_FILE)
        return owned_st.kind == FS_KIND_DIR ? FS_ISDIR : FS_INVAL;
    // A new name only when the look says there is none (the name, or a directory on the way to
    // it). Any other answer is the caller's: nothing was changed, and it doesn't go on.
    fs_err_t look = fs_stat(who, dest, &owned_st);
    if (look != FS_OK && !not_found(look))
        return look;
    bool over = look == FS_OK && owned_st.kind == FS_KIND_FILE;
    unsigned mode = over ? owned_st.mode & 0777u : fresh & 0777u & ~FS_UMASK;
    // Root's save or copy over somebody's file leaves it theirs. The firmware's own files
    // (FS_SYSTEM) are never made anybody's. The owner first, then the mode: a failure of either
    // is returned, and the file is private still.
    // What is used of the buffer is read before fs_set_owner() and fs_set_mode(), which fill it.
    if (over && (who->flags & FS_CRED_ROOT) && (owned_st.uid || owned_st.gid)) {
        uint16_t uid = owned_st.uid, gid = owned_st.gid;
        fs_err_t err = fs_set_owner(who, path, uid, gid);
        if (err != FS_OK)
            return err;
    }
    return mode == FS_MODE_FILE_PRIVATE ? FS_OK : fs_set_mode(who, path, mode);
}

fs_err_t fs_take_perm(const fs_cred_t *who, const char *path, unsigned mode, uint16_t uid, uint16_t gid, bool same) {
    mode &= same ? 0777u : 0777u & ~FS_UMASK;
    if (fs_cred_is_root(who)) {
        if (uid || gid) {
            fs_err_t err = fs_set_owner(who, path, uid, gid);
            if (err != FS_OK)
                return err;
        }
    } else if (!same && gid != who->gid) {
        mode = (mode & ~0070u) | (mode & (mode << 3) & 0070u);
    }
    return mode == FS_MODE_FILE_PRIVATE ? FS_OK : fs_set_mode(who, path, mode);
}

// Root's alone (permissions.md §3). Of a file that is open it is refused as busy, or goes first,
// just as a remove of it (may_take()).
fs_err_t fs_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    fs_enter();
    fs_err_t err = change_ready(who, path);
    changing_t c;
    if (err == FS_OK && !fs_cred_is_root(who))
        err = FS_ACCES;
    if (err == FS_OK)
        err = clear_to_change(who, path, FS_WANT_ROOT, false, NULL, &c);
    if (err == FS_OK) {
        err = backend->set_owner(who, path, uid, gid);
        changed(who, &c, err);
    }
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
    if (m == FS_MOUNTED) {
        // Not adopted until owners_mount() has read /sys/owners and widened it (fs_set_card_owners()):
        // a mount nothing has judged refuses the ordinary credentials, never lets them in.
        owners = FS_OWNERS_NONE;
        owners_card = card_seen;
    }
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

void fs_set_card_owners(fs_owners_t o) {
    fs_enter();
    follow_card();
    owners = o;
    owners_card = unmounted ? 0 : card_seen;
    fs_leave();
}

void fs_card_event(fs_card_event_t e) {
    fs_enter();
    if (backend && backend->card_event)
        backend->card_event(e);
    fs_leave();
}

static fs_err_t sync_all(bool reset) {
    fs_enter();
    follow_card();
    fs_err_t err = unmounted || !backend ? FS_NOCARD
                   : backend->sync_all ? backend->sync_all(reset) : FS_OK;
    fs_leave();
    return err;
}

fs_err_t fs_sync_all(void) {
    return sync_all(false);
}

fs_err_t fs_sync_for_reset(void) {
    return sync_all(true);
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
                file_close(f, NULL, FS_CLOSE_KEEPS_MODE);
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
    [FS_ACCES] = "permission denied",
    [FS_BUSY] = "in use by another command",
    [FS_NOSPC] = "the card is full",
    [FS_NFILE] = "too many files open at once",
    [FS_NAMETOOLONG] = "name too long",
    [FS_INVAL] = "invalid name",
    [FS_IO] = "the card failed a read or write (sd shows the counts)",
    [FS_NOMEM] = "not enough memory for the file system",
    [FS_NOCARD] = "card not ready",
    [FS_STALE] = "The file/directory object is invalid",
    [FS_REVOKED] = "the file was changed or removed meanwhile: open it again",
    [FS_CORRUPT] = "the file system is damaged (sd check looks)",
    [FS_ROFS] = "the card is read-only after an error: sd unmount, then sd mount",
    [FS_NOEXEC] = "not marked to run: chmod +x",
};

const char *fs_strerror(fs_err_t err) {
    // On a card that isn't adopted every refusal an ordinary user meets is that one (fs.h).
    // Words only: the card as the last call saw it, with no call into the backend.
    fs_owners_t o = owners_seen();
    if (err == FS_ACCES && not_adopted(o))
        return o == FS_OWNERS_NONE ? FS_OWNERS_NONE_WHY : FS_OWNERS_OTHER_WHY;
    if ((unsigned)err < sizeof words / sizeof words[0] && words[err])
        return words[err];
    return "Unknown";
}
