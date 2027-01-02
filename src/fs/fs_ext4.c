// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's lwext4 backend (fs_ext4.h; docs/design/ext4.md §4.5, §5, §15). The layer has
// checked what is the same over every backend before a call comes here (fs.c): the write check,
// the path refusals, the open-file table (lwext4 has no lock: the table is the referee). What
// this file adds:
//   - Paths, walked here before lwext4 sees them (walk()). lwext4 makes the missing directories
//     of a create, says EOK to a mkdir of a directory that exists, and can make a directory and
//     then fail on the rest of the path, which leaves the card refusing writes (#1266). So every
//     path is read here first: '/' separates, empty components and "." are skipped, ".."
//     goes up by the path's text (as lwext4 reads it), a name over 255 bytes is FS_NAMETOOLONG, a
//     missing directory on the way FS_NOPATH and a file on the way FS_NOTDIR. lwext4 gets the
//     path back in canonical form ("/a/b"), and only calls whose answer is known: a create of a
//     name that is missing in a directory that is there, a removal of a name that is there.
//     A name is its bytes: case counts, and '\' and dots or spaces at its end are a name's. A
//     path that names a directory itself (the root, or one ending in '/', "." or "..") is
//     refused by open, remove and rename (FS_INVAL) and is FS_EXIST to mkdir, as in the other
//     backends. A missing name with a '/' after it can only become a directory, as on Linux:
//     mkdir makes it, a create is FS_ISDIR, a file renamed onto it FS_NOTDIR.
//   - Links and special files (§4.7): listed and stat'd as they are, never followed (the walk
//     reads entries, and goes on only through directories), refused by open (FS_INVAL),
//     removed and renamed as names.
//   - Read-only after an error (decisions 32 to 34): after every lwext4 call the device's
//     write_error is read, since lwext4 can return EOK after its writes were refused. Once it is
//     set (a transaction that failed partway, a failed commit, a journal error), or a call that
//     writes found damage, the card is
//     read-only until the next mount: every call that would write is FS_ROFS before lwext4 sees
//     it, reads go on while the cache can drop a clean block, a written handle closes with
//     FS_ROFS and stamps nothing, and the unmount writes nothing (ext4_umount_drop()), so the
//     next mount replays the log. fs_ext4_read_only() says why.
//   - The budget (decision 33): ext4_trans_start_hook refuses a transaction unless the bytes
//     held plus the call's reserve (fs_ext4.h, FS_EXT4_RESERVE and those after it) fit the
//     allocator's budget (ext4_mem.h), after the clean blocks
//     of lwext4's cache are given back (room_for()), and the heap gives what the call may take,
//     held for it until its end (ext4_mem_hold()). A call refused so is FS_NOMEM with the card
//     still writable. Once a call has changed something, neither refuses it any more.
//   - Errors (§4.2): lwext4's errno values mapped (map()); EIO is FS_IO when the card failed a
//     read or write during the call (the device's calls are wrapped and counted), FS_CORRUPT
//     otherwise: damage lwext4 or SOS's checks found.
//   - Times (§4.4): new inodes and a directory whose entries change take the clock's time
//     inside lwext4 (ext4_time_hook); a written file is stamped when it is synced or closed, or
//     with the time fs_close_at() or fs_set_open() gives. ext4's 32-bit times hold 1970 to 2038 here (lwext4
//     writes no epoch bits): another is FS_INVAL to fs_set_times() and fs_set_open(), and fs_close_at() with one
//     closes as fs_close() does.
//   - Identity (decision 23): a file's and a directory's are the inode number and generation,
//     from open, stat, readdir and key_of(), and the open-file table's key is the same pair.
//   - Directory handles keep a cursor (the directory's inode, generation and the key of the last
//     entry given), not lwext4's ext4_dir (about 300 bytes; FS_DIR_STORE is 24), and read each
//     entry straight into the caller's fs_stat_t. Listings go in hash order
//     (ext4_dir_entry_after()): a creation that splits an index leaf moves entries to a later
//     block but keeps their keys, so a listing open across creations gives each entry that was
//     there once (by offset it gave moved ones again). fs_dir_tell() and fs_dir_seek() are the
//     key, 64 bits. "." and ".." are not listed.
//   - A seek past the end of a file open to write extends it with zeros (lwext4 refuses one), a
//     block at a time from a block the allocator lends; open only to read, it stops at the end.
//   - Removing a directory: only an empty one (ext4_dir_is_empty(), and ext4_dir_rm() refuses
//     any other, §5.2). One whose blocks take more than a step is removed in
//     the background, as a large file is (dir_far()).
//   - Removing a large file (decision 29, §4.6 rule 5): one whose blocks take more than one
//     truncation step (FS_EXT4_STEP, 1 MB, or less when they lie in several block groups, whose
//     bitmaps one transaction would all hold: ext4_fs_truncate_step()) is renamed into the
//     removal directory, /.removing, and the call returns; fs_background() then cuts it a step at
//     a time, one transaction each, until it is gone. A replace on rename (fs_rename()'s
//     FS_RENAME_REPLACE, ext4_frename_replace()) moves the file it displaces there too, and
//     removes a short one at once. Every mount looks in the directory again, so a reset only
//     delays what was queued. The directory is the backend's own: left out of the root's listing,
//     and every path into it is FS_ACCES. On a full card the rename can't take a name (ENOSPC,
//     ext4_room_to_add()), so the file is cut by one step in the call, and then moved. The space
//     comes back as the steps run: until then fs_space() doesn't count it, and a write may say
//     FS_NOSPC.
//   - Emptying a long file (#1297): an FS_O_TRUNC open of a file of one name whose blocks reach
//     past a step swaps in a new empty file (swap_empty()) with the old one's mode, owner and
//     time, and the old one goes to the removal directory: the call stays short, and the file's
//     identity is new. A file with another name, or one on a full card, is cut in the call.
//     fs_truncate() refuses a cut freeing more than a step (FS_INVAL): it keeps the identity.
// Paths are canonicalised into two static buffers (FS_EXT4_PATH_MAX each), not on the stack:
// the layer's entry pair serialises every call (§4.6).

#include "fs/fs_ext4.h"

#include <string.h>
#ifdef FS_EXT4_CHECK_NAMES
#include <stdio.h>
#include <stdlib.h>
#endif

#include <ext4.h>
#include <ext4_blockdev.h>
#include <ext4_dir.h>
#include <ext4_dir_idx.h>
#include <ext4_extent.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_journal.h>
#include <ext4_super.h>
#include <ext4_types.h>

#include "core/wdog.h"
#include "fs/ext4_mem.h"
#include "generated/ext4_config.h"      // ext4_user_calloc() and ext4_user_free()

#define DEV "sd"
#define MP "/"
#define ROOT_INO EXT4_INODE_ROOT_INDEX
#define TIME_MAX 0x7FFFFFFF             // 2038-01-19: ext4's 32-bit times as Linux reads them
#define RM_NAME ".removing"             // the removal directory, in the root (decision 29)
#define RM_DIR MP RM_NAME
#define RM_PATH_MAX (sizeof RM_DIR + 11)        // "/.removing/<u32>"

_Static_assert(FS_EXT4_STEP == CONFIG_MAX_TRUNCATE_SIZE, "a background step is lwext4's step");

typedef struct {
    ext4_file f;
    uint32_t gen;
    bool written;                       // since the last stamp
} e4_file_t;

// A listing goes in hash order (ext4_dir_entry_after()): the cursor is the key of the entry last
// given, which a split of the index's leaves doesn't change, so every entry there when the listing
// began is given once (the user's choice, 2026-12-15). `pos` is that key as fs_dir_tell() gives
// it: 0 at the start, else (major hash << 32 | minor hash) + 1.
typedef struct {
    uint32_t ino, gen;
    uint64_t pos;                       // the last entry's key, as above; 0: none yet
    uint32_t last_ino;                  // its inode: the key's last part (UINT32_MAX after a seek)
    bool ended;                         // the end was met: it stays the end until a seek
} e4_dir_t;

// The handles' storage is this backend's state and no more (fs.h): a change here changes it.
_Static_assert(sizeof(e4_file_t) == sizeof(fs_file_store_t), "a file's state is its handle's");
_Static_assert(_Alignof(e4_file_t) <= _Alignof(fs_file_store_t), "and is aligned for it");
_Static_assert(sizeof(e4_dir_t) == sizeof(fs_dir_store_t), "a directory's state is its handle's");
_Static_assert(_Alignof(e4_dir_t) <= _Alignof(fs_dir_store_t), "and is aligned for it");
_Static_assert(sizeof(((fs_stat_t *)0)->name) == 256, "ext4_dir_entry_at() writes 256 bytes");

static e4_file_t *hfile(fs_file_store_t *s) {
    return (e4_file_t *)(void *)s;
}

static const e4_file_t *chfile(const fs_file_store_t *s) {
    return (const e4_file_t *)(const void *)s;
}

static e4_dir_t *hdir(fs_dir_store_t *s) {
    return (e4_dir_t *)(void *)s;
}

static const e4_dir_t *chdir_(const fs_dir_store_t *s) {
    return (const e4_dir_t *)(const void *)s;
}

// The host tests that link no wdog.c feed nothing.
#pragma weak wdog_feed

// The most times one call goes on after lwext4's EAGAIN, 256 blocks without a name each: 32,768
// blocks (128 MB of 4 KB ones) that held names once, a million and more of them. A card reads them in two minutes
// or less; a directory with more isn't listed or removed.
#define EMPTY_STEPS 128

static void empty_step(void) {
    if (wdog_feed)
        wdog_feed();
}

// --- state ----------------------------------------------------------------------------------

static fs_ext4_device_t dev;
static bool registered, mounted;
static fs_card_t card_gen;              // moves on at every mount
static fs_ext4_ro_t ro;
static fs_ext4_mount_info_t mount_info;     // read from the superblock before the mount
static uint32_t block_size;

// The device's calls, wrapped: the failures of the card itself, for map()'s EIO.
static int (*dev_bread)(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt);
static int (*dev_bwrite)(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id,
                         uint32_t blk_cnt);
static uint32_t dev_failures;

// One call's bookkeeping (call_start(), call_end()).
static uint32_t call_failures;          // dev_failures at its start
static uint32_t call_shortages;         // mem_shortages() at its start
static unsigned call_trans;             // transactions started in it
static bool call_changed;               // one of them, ended, changed a block
static size_t call_reserve;             // what its transactions may take (group_join())
static size_t call_hold;                // what the heap holds for it, if that is more
static bool call_refusing;              // the device refused writes already at its start
static bool call_joined;                // it joined a group (group_join())
static bool call_keeps_names;           // it changes no directory's name, place or rights

static char path_a[FS_EXT4_PATH_MAX], path_b[FS_EXT4_PATH_MAX];

// The background removal (decision 29).
static bool rm_pending;                 // the removal directory may hold a file; set at mount
static uint32_t rm_empty;               // the directory there last found empty (rm_first()), or 0
static uint32_t rm_seq;                 // the next name tried in it
static uint32_t rm_refused;             // steps refused in a row
static uint32_t rm_wait;                // fs_background() calls to let pass before the next try

static int wrap_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt) {
    int r = dev_bread(bdev, buf, blk_id, blk_cnt);
    if (r != EOK)
        dev_failures++;
    return r;
}

static int wrap_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id,
                       uint32_t blk_cnt) {
    int r = dev_bwrite(bdev, buf, blk_id, blk_cnt);
    if (r != EOK)
        dev_failures++;
    return r;
}

// The device interface whose calls are wrapped, given back its own when another is attached.
static struct ext4_blockdev_iface *wrapped;

void fs_ext4_attach(const fs_ext4_device_t *d) {
    if (wrapped) {
        wrapped->bread = dev_bread;
        wrapped->bwrite = dev_bwrite;
        wrapped = NULL;
    }
    dev = d ? *d : (fs_ext4_device_t){ 0 };
    if (dev.bd) {
        wrapped = dev.bd->bdif;
        dev_bread = wrapped->bread;
        dev_bwrite = wrapped->bwrite;
        wrapped->bread = wrap_bread;
        wrapped->bwrite = wrap_bwrite;
    }
}

fs_ext4_ro_t fs_ext4_read_only(void) {
    return ro;
}

fs_ext4_mount_info_t fs_ext4_mount_info(void) {
    return mount_info;
}

uint32_t fs_ext4_dropped(void) {
    return dev.bd ? dev.bd->dropped_dirty : 0;
}

// Whether a read emptied the cache while read-only since the mount: lwext4's flag is cleared
// again at the end of the call that made the card read-only (call_end()), so it is kept here.
static bool drained;

bool fs_ext4_drained(void) {
    return drained || (dev.bd && dev.bd->drained);
}

// --- write grouping (design §16) ------------------------------------------------------------
//
// lwext4 starts and stops a transaction inside each writing call. Around a call that joins,
// the backend sets lwext4's hold (ext4_trans_hold()), under which the call's transaction is
// the one left open and stays open: a group. A writing call made without the hold commits the
// group first, inside lwext4's transaction start, so calls that don't join need no code here.

static fs_ext4_group_t group = { FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS,
                                 FS_EXT4_GROUP_BLOCKS };
static fs_ext4_group_stats_t group_stats;
static uint64_t group_bytes;            // file data written into the open group by calls that
                                        // returned FS_OK: what a loss of the group loses
static uint32_t group_changes;          // the other changes such calls put in it
static uint32_t group_since;            // ticks_ms() when it opened
static bool group_freed;                // it holds blocks a delete freed (group_join())
static bool group_late;                 // its age passed and the heap had no room for its commit
static bool group_held;                 // one was left open by the last call that joined

static uint32_t clamp(uint32_t v, uint32_t lo, uint32_t hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

void fs_ext4_group_set(const fs_ext4_group_t *g) {
    bool known = g->mode == FS_EXT4_GROUP_OFF || g->mode == FS_EXT4_GROUP_CLOSE;
    group.mode = known ? g->mode : FS_EXT4_GROUP_SYNC;
    group.kb = clamp(g->kb, FS_EXT4_GROUP_KB_MIN, FS_EXT4_GROUP_KB_MAX);
    group.ms = clamp(g->ms, FS_EXT4_GROUP_MS_MIN, FS_EXT4_GROUP_MS_MAX);
    group.blocks = clamp(g->blocks, FS_EXT4_GROUP_BLOCKS_MIN, FS_EXT4_GROUP_BLOCKS_MAX);
}

fs_ext4_group_t fs_ext4_group_get(void) {
    return group;
}

fs_ext4_group_stats_t fs_ext4_group_stats(void) {
    return group_stats;
}

static bool group_is_open(void) {
    return mounted && ext4_trans_group_blocks(MP) >= 0;
}

uint32_t fs_ext4_group_wait_ms(void) {
    if (!group_is_open() || ro)
        return UINT32_MAX;
    if (!dev.ticks_ms)
        return 0;
    uint32_t age = dev.ticks_ms() - group_since;
    return age >= group.ms ? 0 : group.ms - age;
}

bool fs_ext4_group_late(void) {
    return group_late && group_is_open();
}

// The allocator's reclaim (ext4_mem_reclaim): the clean blocks of lwext4's cache given back, so
// that a request the budget or the heap would refuse is made again once, whatever asks (a read in
// a call, a journal block in a commit, a transaction's records). Nothing is written here: an
// allocation can be inside a walk of the journal's lists, which a write would change under it.
static void reclaim_cache(void) {
    if (mounted)
        ext4_cache_trim(MP, false);
}

static bool room_for(size_t need) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    if (!s.budget || (s.now <= s.budget && s.budget - s.now >= need))
        return true;
    // Also the blocks committed groups left waiting for their checkpoint, written to their place
    // first: at a call's start or a transaction's, where no walk of the journal is going on.
    if (mounted)
        ext4_cache_trim(MP, true);
    ext4_mem_stats(&s);
    return s.now <= s.budget && s.budget - s.now >= need;
}

// The same of the heap (decision 33), its reserve included, and kept for the call until its end
// (call_end()): core 1 may allocate meanwhile.
static bool heap_hold(size_t need) {
    if (ext4_mem_hold(need))
        return true;
    if (mounted)
        ext4_cache_trim(MP, true);
    return ext4_mem_hold(need);
}

static size_t call_needs(void) {
    return call_hold > call_reserve ? call_hold : call_reserve;
}

// --- remembered directories (design note §9.5, #1331) -----------------------------------------
//
// The last directories lookup() found, so that work on many files in one directory doesn't read
// the path's blocks again for each: the small cache doesn't keep them from one call to the next.
// Only what is there is remembered, never that a name is missing.
//
// A call that starts a transaction or joins a group forgets them all, before it changes anything
// (trans_hook(), group_join()). The exceptions set call_keeps_names after their call_start(): they
// change no directory's name, place, owner or mode. An unmount forgets as well, and nothing
// remembered is used while the card is read-only: what a lost group had made is still in the
// cache then, and gone once a read empties it.
//
// A path of more directories than are kept is read from the top at each call: every one it looks
// up puts out one it needs next (#1737).
#define DIRS_KEPT     16
#define DIR_NAME_MAX  64                // a longer name is looked up each time

typedef struct {
    uint16_t uid, gid, mode;
} own_t;

typedef struct {
    uint32_t dir;                       // the directory the name is in; 0: a free entry
    uint32_t ino;                       // what it names, a directory
    uint16_t uid, gid, mode;            // `dir`'s, for the test of who may pass through it
    uint8_t len;
    char name[DIR_NAME_MAX];
} dir_kept_t;

static dir_kept_t dirs[DIRS_KEPT];      // the last used first

static void dirs_forget(void) {
    memset(dirs, 0, sizeof dirs);
}

// Entry `i` first in the list. Its own frame, so that no entry is on the stack while the card is
// read.
static __attribute__((noinline)) void dirs_to_front(unsigned i) {
    const dir_kept_t d = dirs[i];
    memmove(&dirs[1], &dirs[0], i * sizeof dirs[0]);
    dirs[0] = d;
}

// What a lookup found, first in the list; the last goes. `o` is the owner and mode of `dir`.
static void dirs_add(uint32_t dir, const own_t *o, const char *name, size_t len, uint32_t ino) {
    memmove(&dirs[1], &dirs[0], (DIRS_KEPT - 1) * sizeof dirs[0]);
    dir_kept_t *d = &dirs[0];
    memset(d, 0, sizeof *d);            // whole entries are compared in the host tests
    d->dir = dir;
    d->ino = ino;
    d->uid = o->uid;
    d->gid = o->gid;
    d->mode = o->mode;
    d->len = (uint8_t)len;
    memcpy(d->name, name, len);
}

static const dir_kept_t *dirs_find(uint32_t dir, const char *name, size_t len) {
    if (ro)
        return NULL;
    for (unsigned i = 0; i < DIRS_KEPT && dirs[i].dir; i++) {
        if (dirs[i].dir == dir && dirs[i].len == len && !memcmp(dirs[i].name, name, len)) {
            if (i)
                dirs_to_front(i);
            return &dirs[0];
        }
    }
    return NULL;
}

// Whether a change to `ino`, which a directory entry of type `type` names, leaves all this as it
// is: a file, and not on a damaged card a directory looked through under another entry.
static bool dirs_apart(uint32_t ino, uint8_t type) {
    for (unsigned i = 0; i < DIRS_KEPT; i++)
        if (dirs[i].dir == ino)
            return false;
    return type == EXT4_DE_REG_FILE;
}

// lwext4's question before a call that doesn't join commits the open group
// (ext4_trans_group_hook): short of heap for it, the call is refused and the group stays open.
// From here the budget refuses nothing, as in group_commit(); the call's end takes that back.
static int group_hook(void) {
    if (!heap_hold(FS_EXT4_RESERVE_COMMIT))
        return ENOMEM;
    ext4_mem_admitted = true;
    return EOK;
}

// How many blocks lwext4 may cache: its threshold, and the open group's blocks on top while the heap
// has them above its reserve (HEAP_RESERVE: what a login or a TLS handshake needs). A group's
// blocks can't leave the cache before its commit: counted in the threshold, 7 of the Pico 2 W's 8 left
// one for all the lookups. Asked between calls, so what the group grows by in a call counts.
static void cache_size_for_group(void) {
    if (!mounted || !dev.bd || !dev.bd->bc)
        return;
    struct ext4_bcache *bc = dev.bd->bc;
    const uint32_t most = CONFIG_BLOCK_DEV_CACHE_SIZE;
    const int held = ext4_trans_group_blocks(MP);
    uint32_t more = held > 0 ? (uint32_t)held : 0;
    if (more) {
        // Those not in the cache yet; one at least, so a heap that got short is noticed.
        uint32_t lack = bc->ref_blocks < most + more ? most + more - bc->ref_blocks : 1;
        void *p = ext4_mem_raw_alloc((lack < more ? lack : more) * (ext4_mem_big + EXT4_MEM_HEADER),
                                     true, false);
        if (p)
            ext4_mem_raw_free(p);
        else
            more = 0;
    }
    bc->cnt = most + more;
}

// The open group committed now (lwext4's error number; EOK when none is open). A commit that
// fails sets the device's write_error, which call_end() reads: the caller is inside a call.
static int group_commit(void) {
    ext4_trans_hold(MP, false);
    if (!group_is_open())
        return EOK;
    // Nothing of the group can be undone: the budget doesn't refuse its commit, and what that takes
    // is held, if the heap has it. The callers that can wait have asked before.
    heap_hold(FS_EXT4_RESERVE_COMMIT);
    bool admitted = ext4_mem_admitted;
    ext4_mem_admitted = true;
    int r = ext4_trans_group_commit(MP);
    ext4_mem_admitted = admitted;
    group_held = false;
    if (r == EOK && !dev.bd->write_error) {
        group_stats.commits++;
        group_bytes = 0;
        group_changes = 0;
    }
    cache_size_for_group();
    return r;
}

// At a call's end: a group that was left open and is gone without a commit made here was
// committed inside lwext4, by the transaction start of a call that didn't join. (One that a
// failure took leaves write_error set, and go_read_only() counts what it held.)
static void group_settle(void) {
    if (!group_held || group_is_open())
        return;
    group_held = false;
    cache_size_for_group();
    if (dev.bd && !dev.bd->write_error) {
        group_stats.commits++;
        group_bytes = 0;
        group_changes = 0;
    }
}

// What a joining call does to the volume's blocks.
typedef enum {
    GROUP_PLAIN,                        // neither (a time stamp)
    GROUP_ALLOCS,                       // may allocate: a write, a create, a mkdir, a rename
    GROUP_FREES,                        // frees, and allocates nothing: a delete, an rmdir
} group_use_t;

// Before a call that joins; group_joined() after it, always. Nothing in the off mode: the call
// is then a transaction of its own, which commits a group left from another mode.
//
// Freed blocks: lwext4's allocator would give out again at once the blocks a delete freed in
// this group, and the new owner's data goes straight to the card, while on the card the old
// owner has them until the commit. A reset in between would show that data in the file not yet
// deleted, or in a directory (found by the cut test, tests/test_fs_ext4_cuts.c). So a group
// that holds frees is committed before a call that may allocate.
//
// The budget: a transaction starts only with the call's `reserve` left (decision 33,
// trans_hook()). A call that joins starts none, so a group that left less than that is committed
// here, and the call then starts its own, which asks the hook. With too little heap even for that
// commit the call doesn't join: lwext4 refuses it at its start (group_hook()), the group kept.
static void group_join(group_use_t use, size_t reserve) {
    call_reserve = reserve;
    call_joined = false;
    if (!call_keeps_names)
        dirs_forget();                  // here too: a call that joins may start no transaction
    if (group.mode == FS_EXT4_GROUP_OFF)
        return;
    if (group_is_open()) {
        // The budget only says here whether the group is committed first: a call that joins isn't
        // refused by it. What the call may take is what the heap holds for it.
        const size_t room = reserve == FS_EXT4_RESERVE_JOIN ? FS_EXT4_ROOM_JOIN : reserve;
        bool short_of = !room_for(room) || !heap_hold(call_needs());
        // Its failure sets write_error: the device refuses the call's writes from then on, and
        // the call's end turns the result into FS_ROFS (call_end()).
        if ((group_freed && use == GROUP_ALLOCS) || short_of) {
            if (!heap_hold(FS_EXT4_RESERVE_COMMIT))
                return;
            group_commit();
        }
    }
    // A group whose commit just failed is gone, and what it held stays counted for
    // go_read_only(), which the call's end reaches.
    if (!group_is_open() && !dev.bd->write_error) {
        group_bytes = 0;
        group_changes = 0;
        group_freed = false;
        group_late = false;
        group_since = dev.ticks_ms ? dev.ticks_ms() : 0;
    }
    if (use == GROUP_FREES)
        group_freed = true;
    call_joined = true;
    if (group_is_open())
        ext4_mem_admitted = true;       // it starts no transaction: trans_hook() isn't asked
    ext4_trans_hold(MP, true);
}

// Whether the open group leaves the budget too little for the next call to look its path up
// (FS_EXT4_ROOM_LOOKUP): its blocks can't be given back, so every later call would be refused.
static bool group_fills_budget(void) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    size_t kept = (size_t)ext4_trans_group_blocks(MP) * (ext4_mem_big + EXT4_MEM_HEADER) +
                  (s.now - s.big_now);
    return s.budget && kept + FS_EXT4_ROOM_LOOKUP > s.budget;
}

// After the call: `r` is its result, `n` the bytes of file data it wrote. Commits at the size
// and block limits (the age is fs_background()'s), when the group fills the budget, and when a block came from the heap's reserve,
// which is not kept past the call. The result to give call_end().
static int group_joined(int r, size_t n) {
    if (!call_joined)
        return r;
    ext4_trans_hold(MP, false);
    if (!group_is_open())
        return r;                       // the call's failure took the group, or it never opened
    group_held = true;
    group_bytes += n;                   // also what a write put before the card was full
    if (r == EOK && !n)
        group_changes++;
    if (ext4_mem_reserve_used || group_bytes >= (uint64_t)group.kb * 1024 ||
        ext4_trans_group_blocks(MP) >= (int)group.blocks || group_fills_budget()) {
        int c = group_commit();
        if (r == EOK)
            r = c;
    }
    cache_size_for_group();
    return r;
}

// lwext4's clock (ext4_time_hook): a new inode's times, a changed directory's.
static struct ext4_time time_hook(void) {
    fs_time_t t = dev.now ? dev.now() : (fs_time_t){ 0 };
    return t.sec < 0          ? (struct ext4_time){ 0 }
           : t.sec > TIME_MAX ? (struct ext4_time){ .sec = TIME_MAX }
                              : (struct ext4_time){ .sec = (uint32_t)t.sec, .nsec = t.nsec };
}

// lwext4's transaction start (ext4_trans_start_hook), the only place that refuses a call for
// memory (decision 33): before it has changed anything. The budget must leave the call's reserve,
// and the heap gives what the call may take, held until its end. From the first change on nothing
// is refused, since nothing can be undone: lwext4 may then pass the budget, and a later
// transaction of the call only holds again what the heap can give. (lwext4 starts some that change
// nothing: a removal's outer one, ext4_dir_rm()'s walk. The mount's trans_changed is the last
// transaction's until this one starts.)
static int trans_hook(void) {
    if (!call_keeps_names)
        dirs_forget();
    if (call_trans && ext4_mount_fs(MP)->trans_changed)
        call_changed = true;
    if (call_changed) {
        heap_hold(call_needs());
    } else {
        size_t reserve = call_reserve;
        if (call_trans && reserve > FS_EXT4_RESERVE)
            reserve = FS_EXT4_RESERVE;
        if (!room_for(reserve) || !heap_hold(call_needs()))
            return ENOMEM;
    }
    call_trans++;
    ext4_mem_admitted = true;
    return EOK;
}

// ext4_fwrite()'s question before each block it allocates (ext4_write_room_hook), asked of the
// budget and the heap. Only clean blocks are given back for it: the transaction is open. For a
// call's first block without the room, write_needs is what to ask for at the start of the next
// try (write_steps()): the block's need and the inode's block, read before this.
static size_t write_needs;

// A block was allowed in this ext4_fwrite(). lwext4's `first` says something else: whether nothing
// is changed yet, which a write that began in a block the file had already isn't, though its first
// new block takes as much as any.
static bool write_allowed;

static bool write_room_hook(bool first, uint32_t tree) {
    size_t need = !write_allowed && !tree ? FS_EXT4_RESERVE_FIRST
                                          : FS_EXT4_RESERVE_BLOCK + tree * FS_EXT4_RESERVE_TREE;
    for (int trimmed = 0; trimmed < 2; trimmed++) {
        ext4_mem_stats_t s;
        ext4_mem_stats(&s);
        if ((!s.budget || (s.now <= s.budget && s.budget - s.now >= need)) &&
            ext4_mem_hold(need)) {
            write_allowed = true;
            return true;
        }
        if (!trimmed)
            ext4_cache_trim(MP, false);
    }
    if (first)
        write_needs = need + FS_EXT4_RESERVE_AGAIN;
    return false;
}

// --- errors and read-only -------------------------------------------------------------------

static void go_read_only(fs_ext4_ro_t why) {
    if (ro == FS_EXT4_WRITABLE)
        ro = why;
    // The device refuses every write from now on, as after a failed transaction (#1266).
    if (dev.bd && !dev.bd->write_error)
        dev.bd->write_error = EROFS;
    // A group still open will never be committed, and one whose commit failed is gone: what
    // earlier calls put in it is lost (decision 45), and its blocks are dropped so that they can
    // leave the cache with the rest (decision 32).
    group_stats.lost_bytes += group_bytes;
    group_stats.lost_changes += group_changes;
    group_bytes = 0;
    group_changes = 0;
    group_held = false;
    if (mounted)
        ext4_trans_group_abort(MP);
    cache_size_for_group();             // no group: the first read that needs room empties the cache
}

// Allocations the budget or the heap refused so far.
static uint32_t mem_shortages(void) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    return s.refused + s.failed;
}

// The end of the layer's call, whatever it returned (fs_leave()): blocks that came from the heap's
// reserve, or passed the budget, go back, the cache's clean ones and those that wait for their
// checkpoint, written first.
// A group in the reserve was committed (group_joined()). Once the card is read-only the cache
// goes unwritten, as the first read that needs room would have it (decision 32). A write that
// fails here is of a block the journal has: the call's result stands, and the next mount puts it
// home.
static void e_call_done(void) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    if (!ext4_mem_reserve_used && (!s.budget || s.now <= s.budget))
        return;
    ext4_mem_reserve_used = false;
    if (!mounted)
        return;
    ext4_cache_trim(MP, !dev.bd->write_error);
    if (dev.bd->write_error) {
        if (!ro)
            go_read_only(FS_EXT4_RO_WRITE_ERROR);
        ext4_cache_drain(MP);
    }
}

static void call_start(void) {
    call_failures = dev_failures;
    call_shortages = mem_shortages();
    call_trans = 0;
    call_changed = false;
    call_reserve = FS_EXT4_RESERVE;
    call_hold = 0;
    call_keeps_names = false;
    call_refusing = dev.bd && dev.bd->write_error;
}

// lwext4's errno to fs_err_t (§4.2).
static fs_err_t map(int r) {
    switch (r) {
    case EOK:       return FS_OK;
    case ENOENT:    return FS_NOENT;
    case ENOTDIR:   return FS_NOTDIR;
    case EISDIR:    return FS_ISDIR;
    case EEXIST:    return FS_EXIST;
    case ENOTEMPTY: return FS_NOTEMPTY;
    case ENOSPC:
    case EFBIG:                         // past the largest file
    case EMLINK:    return FS_NOSPC;    // a directory with all the subdirectories it can hold
    case ENOMEM:    return FS_NOMEM;
    case EROFS:     return FS_ROFS;
    case EINVAL:    return FS_INVAL;
    case EPERM:
    case EACCES:    return FS_ACCES;
    case ENXIO:
    case ENODEV:    return FS_NOCARD;
    case ENOTSUP:   return FS_CORRUPT;  // a feature the shape check let through on an inode
    case EIO:       return dev_failures != call_failures ? FS_IO : FS_CORRUPT;
    }
    return FS_IO;
}

// The end of every lwext4 call: its result mapped, and the card read-only if the call left the
// device refusing writes (whatever lwext4 returned: an EOK is FS_ROFS, since its writes were
// refused), or if a call that writes found damage. A call made while read-only already keeps its own
// result: a read that needed no write (call_refusing, from the call_start() just before it).
static fs_err_t call_end(int r, bool writes) {
    group_settle();
    ext4_mem_admitted = false;
    ext4_mem_hold_end();
    fs_err_t err = map(r);
    if (dev.bd && dev.bd->write_error) {
        if (!call_refusing && err == FS_OK)
            err = FS_ROFS;
        // No room because blocks that wait to be written to their place couldn't be: what failed
        // is the card (#1580).
        if (!call_refusing && err == FS_NOMEM && dev_failures != call_failures)
            err = FS_IO;
        // The call that met the error may have emptied the cache partway (a read that needed
        // room), then gone on changing blocks it can leave clean. The next read that needs room
        // empties it again (decision 32), and the cache matches the card from then on: no call
        // after this one changes anything.
        if (!call_refusing && dev.bd->drained) {
            drained = true;
            dev.bd->drained = false;
        }
        bool memory = dev_failures == call_failures && mem_shortages() != call_shortages;
        go_read_only(memory ? FS_EXT4_RO_REFUSED_PARTWAY : FS_EXT4_RO_WRITE_ERROR);
    } else if (writes && err == FS_CORRUPT) {
        go_read_only(FS_EXT4_RO_DAMAGE);
    }
    return err;
}

// --- paths ----------------------------------------------------------------------------------

typedef struct {
    uint32_t ino;                       // what the path names; 0 when it is missing
    uint32_t parent;                    // the directory its last name is in
    uint8_t type;                       // EXT4_DE_* of ino
    bool origin;                        // a directory itself: the root, or after '/', ".", ".."
    bool dir_only;                      // missing, with a separator after: only a directory
    size_t name;                        // the last name's offset in the canonical path
} at_t;

static bool is_sep(char c) {
    return c == '/';
}

// The entry `name` (`len` bytes) in directory `dir`. With `who`, the directory must be one `who` may
// pass through (execute, permissions.md §4): the test of every directory on a path, made where
// its inode is already in hand. NULL tests nothing. A directory found is remembered.
static int lookup_on_card(const fs_cred_t *who, uint32_t dir, const char *name, size_t len,
                          uint32_t *ino, uint8_t *type) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return ENODEV;
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(fs, dir, &ref);
    if (r != EOK)
        return r;
    if (!ext4_inode_is_type(&fs->sb, ref.inode, EXT4_INODE_MODE_DIRECTORY)) {
        ext4_fs_put_inode_ref(&ref);
        return ENOTDIR;
    }
    const own_t o = { .uid = (uint16_t)ext4_inode_get_uid(ref.inode),
                      .gid = (uint16_t)ext4_inode_get_gid(ref.inode),
                      .mode = (uint16_t)(ext4_inode_get_mode(&fs->sb, ref.inode) & 07777) };
    if (who && !fs_access_ok(who, o.uid, o.gid, o.mode, true, FS_ACC_X)) {
        ext4_fs_put_inode_ref(&ref);
        return EACCES;
    }
    struct ext4_dir_search_result res;
    r = ext4_dir_find_entry(&res, &ref, name, (uint32_t)len);
    if (r == EOK) {
        *ino = ext4_dir_en_get_inode(res.dentry);
        *type = ext4_dir_en_get_inode_type(&fs->sb, res.dentry);
    }
    ext4_dir_destroy_result(&ref, &res);
    int put = ext4_fs_put_inode_ref(&ref);
    if (r == EOK)
        r = put;
    if (r == EOK && *type == EXT4_DE_DIR && len <= DIR_NAME_MAX)
        dirs_add(dir, &o, name, len, *ino);
    return r;
}

#ifdef FS_EXT4_CHECK_NAMES
// The host tests' check of every remembered answer against the card's, the directory's owner and
// mode with it. A failed read says nothing.
bool fs_ext4_check_names = true;
static void check_kept(const fs_cred_t *who, uint32_t dir, const char *name, size_t len, int r,
                       uint32_t ino) {
    uint32_t real = 0;
    uint8_t type = 0;
    dir_kept_t was[DIRS_KEPT];
    memcpy(was, dirs, sizeof was);
    int c = lookup_on_card(who, dir, name, len, &real, &type);
    bool same = c == r && (c != EOK || (real == ino && type == EXT4_DE_DIR &&
                                        !memcmp(&dirs[0], &was[0], sizeof was[0])));
    memcpy(dirs, was, sizeof dirs);
    if (same || c == EIO || c == ENOMEM)
        return;
    fprintf(stderr, "remembered: %.*s in %u: %d, inode %u; on the card: %d, inode %u\n", (int)len,
            name, (unsigned)dir, r, (unsigned)ino, c, (unsigned)real);
    abort();
}
#endif

static int lookup(const fs_cred_t *who, uint32_t dir, const char *name, size_t len, uint32_t *ino,
                  uint8_t *type) {
    const dir_kept_t *d = dirs_find(dir, name, len);
    if (!d)
        return lookup_on_card(who, dir, name, len, ino, type);
    int r = who && !fs_access_ok(who, d->uid, d->gid, d->mode, true, FS_ACC_X) ? EACCES : EOK;
    if (r == EOK) {
        *ino = d->ino;
        *type = EXT4_DE_DIR;
    }
#ifdef FS_EXT4_CHECK_NAMES
    if (fs_ext4_check_names)
        check_kept(who, dir, name, len, r, d->ino);
#endif
    return r;
}

// Reads `path` (absolute: the layer checked it) into `buf` as lwext4 is to see it, and says
// what it names. Every failure is a lookup's, before anything is changed; damage found on the
// way of a call that `writes` makes the card read-only all the same (decision 34).
// The directory a canonical path ("/a/b", every name on it a directory just walked) names. ".."
// goes up by the text, as lwext4 will read the path, not through the directory's own ".." entry,
// which a damaged card may have wrong.
static int resolve(const char *canon, uint32_t *ino) {
    *ino = ROOT_INO;
    for (const char *p = canon;;) {
        while (*p == '/')
            p++;
        if (!*p)
            return EOK;
        size_t n = strcspn(p, "/");
        uint32_t next = 0;
        uint8_t t = 0;
        int r = lookup(NULL, *ino, p, n, &next, &t);
        // Each name was a directory a moment ago: missing now, or not a directory, the card is
        // wrong (FS_CORRUPT, and read-only in a call that writes).
        if (r != EOK)
            return r == ENOENT || r == ENOTDIR ? EIO : r;
        if (t != EXT4_DE_DIR)
            return EIO;
        *ino = next;
        p += n;
    }
}

#ifdef FS_EXT4_CHECK_NAMES
// The host tests' check of a start handed to lwext4: a walk of the whole path on the card, nothing
// remembered, must lead to the same directory, and to the same file in it (or none). A failed read
// says nothing.
static void check_from(const char *canon, const at_t *at) {
    dir_kept_t was[DIRS_KEPT];
    memcpy(was, dirs, sizeof was);
    uint32_t dir = ROOT_INO, ino = ROOT_INO;
    int r = EOK;
    for (const char *p = canon + 1; r == EOK && *p;) {
        size_t n = strcspn(p, "/");
        uint8_t type = 0;
        dir = ino;
        ino = 0;
        r = lookup_on_card(NULL, dir, p, n, &ino, &type);
        if (!p[n])
            break;
        p += n + 1;
    }
    memcpy(dirs, was, sizeof dirs);
    if (r == EIO || r == ENOMEM ||
        (dir == at->parent && ino == at->ino && canon[at->name - 1] == '/' &&
         !strchr(canon + at->name, '/')))
        return;
    fprintf(stderr, "start: %s from directory %u, inode %u; on the card: %u, inode %u\n", canon,
            (unsigned)at->parent, (unsigned)at->ino, (unsigned)dir, (unsigned)ino);
    abort();
}
#endif

// For lwext4, where its own walk to a file may begin: at the directory this call's walk() found
// for the last name of `canon` (#1695). Asked before the call_start() of the change; no call in
// between has moved or removed a directory on the way.
static struct ext4_walk_from from_parent(const char *canon, const at_t *at) {
#ifdef FS_EXT4_CHECK_NAMES
    if (fs_ext4_check_names)
        check_from(canon, at);
#else
    (void)canon;
#endif
    return (struct ext4_walk_from){ .dir = at->parent, .name = (uint32_t)at->name };
}

static fs_err_t walk(const fs_cred_t *who, const char *path, char *buf, at_t *at, bool writes) {
    if (!mounted)
        return FS_NOCARD;
    size_t o = 1;
    buf[0] = '/';
    buf[1] = 0;
    *at = (at_t){ .ino = ROOT_INO, .parent = ROOT_INO, .type = EXT4_DE_DIR, .origin = true,
                  .name = 1 };
    call_start();
    for (const char *p = path;;) {
        while (is_sep(*p))
            p++;
        if (!*p)
            break;
        size_t n = strcspn(p, "/");
        if (!at->ino)
            return FS_NOPATH;                   // a directory on the way is missing
        if (at->type != EXT4_DE_DIR)
            return FS_NOTDIR;                   // a file (or a link) on the way
        bool dot = n == 1 && p[0] == '.';
        bool dotdot = n == 2 && p[0] == '.' && p[1] == '.';
        if (dot || dotdot) {
            if (dotdot && at->ino != ROOT_INO) {
                while (o > 1 && buf[o - 1] != '/')
                    o--;
                if (o > 1)
                    o--;
                buf[o] = 0;
                uint32_t up = 0;
                int r = resolve(buf, &up);
                if (r != EOK)
                    return call_end(r, writes);
                at->ino = up;
                at->type = EXT4_DE_DIR;
                at->parent = 0;                 // unknown, and not needed: an origin
            }
            at->origin = true;
            p += n;
            continue;
        }
        if (n > EXT4_DIRECTORY_FILENAME_LEN)
            return FS_NAMETOOLONG;
        if (o + 1 + n >= FS_EXT4_PATH_MAX)
            return FS_NAMETOOLONG;
        if (at->ino == ROOT_INO && n == sizeof RM_NAME - 1 && !memcmp(p, RM_NAME, n))
            return FS_ACCES;                    // the removal directory is the backend's
        if (o > 1)
            buf[o++] = '/';
        at->name = o;
        memcpy(buf + o, p, n);
        o += n;
        buf[o] = 0;
        at->parent = at->ino;
        at->origin = false;
        uint32_t ino = 0;
        uint8_t t = 0;
        int r = lookup(who, at->parent, p, n, &ino, &t);
        if (r != EOK && r != ENOENT)
            return call_end(r, writes);
        at->ino = r == EOK ? ino : 0;
        at->type = r == EOK ? t : 0;
        p += n;
    }
    // A trailing separator after a name: the name must be a directory. One that is there is named
    // itself; a missing one can only be made a directory (mkdir), as on Linux.
    size_t len = strlen(path);
    if (len > 1 && is_sep(path[len - 1]) && !at->origin) {
        if (!at->ino) {
            at->dir_only = true;
            return FS_OK;
        }
        at->origin = true;
    }
    if (at->origin && !at->ino)
        return FS_NOENT;
    if (at->origin && at->type != EXT4_DE_DIR)
        return FS_NOTDIR;
    return FS_OK;
}

// An inode's generation, link count and mode.
static int inode_info(uint32_t ino, uint32_t *gen, uint32_t *links, uint32_t *mode) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return ENODEV;
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(fs, ino, &ref);
    if (r != EOK)
        return r;
    if (gen)
        *gen = ext4_inode_get_generation(ref.inode);
    if (links)
        *links = ext4_inode_get_links_cnt(ref.inode);
    if (mode)
        *mode = ext4_inode_get_mode(&fs->sb, ref.inode);
    return ext4_fs_put_inode_ref(&ref);
}

static fs_kind_t kind_of_mode(uint32_t mode) {
    switch (mode & EXT4_INODE_MODE_TYPE_MASK) {
    case EXT4_INODE_MODE_FILE:      return FS_KIND_FILE;
    case EXT4_INODE_MODE_DIRECTORY: return FS_KIND_DIR;
    case EXT4_INODE_MODE_SOFTLINK:  return FS_KIND_LINK;
    }
    return FS_KIND_OTHER;
}

// The inode's fields into st; st->name is the caller's.
static int fill_stat(uint32_t ino, fs_stat_t *st) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return ENODEV;
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(fs, ino, &ref);
    if (r != EOK)
        return r;
    uint32_t mode = ext4_inode_get_mode(&fs->sb, ref.inode);
    st->kind = (uint8_t)kind_of_mode(mode);
    st->size = ext4_inode_get_size(&fs->sb, ref.inode);
    struct ext4_time t = ext4_inode_get_modif_time(&fs->sb, ref.inode);
    st->mtime = (fs_time_t){ .sec = t.sec, .nsec = t.nsec };
    st->id = (fs_id_t){ ino, ext4_inode_get_generation(ref.inode) };
    st->mode = (uint16_t)(mode & 07777);
    st->uid = (uint16_t)ext4_inode_get_uid(ref.inode);
    st->gid = (uint16_t)ext4_inode_get_gid(ref.inode);
    return ext4_fs_put_inode_ref(&ref);
}

// --- the access test (permissions.md §3, §4) ------------------------------------------------

static int inode_own(uint32_t ino, own_t *o) {
    *o = (own_t){0};                    // never read as it was if the inode can't be
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return ENODEV;
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(fs, ino, &ref);
    if (r != EOK)
        return r;
    o->uid = (uint16_t)ext4_inode_get_uid(ref.inode);
    o->gid = (uint16_t)ext4_inode_get_gid(ref.inode);
    o->mode = (uint16_t)(ext4_inode_get_mode(&fs->sb, ref.inode) & 07777);
    return ext4_fs_put_inode_ref(&ref);
}

// `want` (FS_ACC_*) on the directory `dir` the last name is in.
static fs_err_t dir_access(const fs_cred_t *who, uint32_t dir, unsigned want, own_t *o) {
    if (!who)
        return FS_OK;
    call_start();
    fs_err_t err = call_end(inode_own(dir, o), false);
    if (err == FS_OK && !fs_access_ok(who, o->uid, o->gid, o->mode, true, want))
        err = FS_ACCES;
    return err;
}

// The entry of `at` taken out of its directory (a remove, a rename's source, a name replaced):
// write and execute on the directory, and the sticky rule for the entry.
static fs_err_t entry_taken(const fs_cred_t *who, const at_t *at) {
    if (!who)
        return FS_OK;
    own_t d = {0}, e = {0};
    fs_err_t err = dir_access(who, at->parent, FS_ACC_W | FS_ACC_X, &d);
    if (err != FS_OK || !(d.mode & FS_MODE_STICKY))
        return err;
    call_start();
    err = call_end(inode_own(at->ino, &e), false);
    if (err == FS_OK && !fs_sticky_ok(who, d.uid, d.mode, e.uid))
        err = FS_ACCES;
    return err;
}

// What an open for `flags` of the file `at` names needs of it: read, write, and to run read and
// execute. A file that may be read but not run is FS_NOEXEC; one that may not be read is FS_ACCES,
// whatever its execute flag says.
static fs_err_t file_access(const fs_cred_t *who, const at_t *at, unsigned flags) {
    unsigned want = ((flags & FS_O_READ) ? FS_ACC_R : 0) |
                    ((flags & (FS_O_WRITE | FS_O_TRUNC | FS_O_APPEND)) ? FS_ACC_W : 0) |
                    ((flags & FS_O_EXEC) ? FS_ACC_X : 0);
    if (!who)
        return FS_OK;
    own_t o = {0};
    call_start();
    fs_err_t err = call_end(inode_own(at->ino, &o), false);
    if (err != FS_OK || fs_access_ok(who, o.uid, o.gid, o.mode, false, want))
        return err;
    return (flags & FS_O_EXEC) && fs_access_ok(who, o.uid, o.gid, o.mode, false, want & ~FS_ACC_X)
               ? FS_NOEXEC : FS_ACCES;
}

// The inode behind a file's entry is a file's, and in use. On a damaged card it can be
// another: FS_CORRUPT, and the card read-only when the open is one that writes (decision 34).
static fs_err_t is_a_file(uint32_t ino, bool writes) {
    uint32_t links = 0, mode = 0;
    call_start();
    int r = inode_info(ino, NULL, &links, &mode);
    if (r == EOK && (!links || kind_of_mode(mode) != FS_KIND_FILE))
        r = EIO;
    return call_end(r, writes);
}

// The test of key_of(): what the call that is about to be made would need of what `at` names.
static fs_err_t want_access(const fs_cred_t *who, const at_t *at, unsigned want) {
    if (!who || !at->ino || at->origin)
        return FS_OK;
    if (want & 0xFFu)
        return at->type == EXT4_DE_REG_FILE ? file_access(who, at, want) : FS_OK;
    if (want & (FS_WANT_REMOVE | FS_WANT_MOVE_FROM | FS_WANT_MOVE_TO))
        return entry_taken(who, at);
    return FS_OK;
}

// A time ext4 holds here, or false.
static bool time_ok(int64_t t) {
    return t >= 0 && t <= TIME_MAX;
}

// The same with its fraction, as lwext4 takes it, into *to.
static bool time_held(fs_time_t t, struct ext4_time *to) {
    if (!time_ok(t.sec) || t.nsec > 999999999)
        return false;
    *to = (struct ext4_time){ .sec = (uint32_t)t.sec, .nsec = t.nsec };
    return true;
}

// Joins the group; the caller commits it or not (e_sync(), e_close()).
static fs_err_t stamp(uint32_t ino, struct ext4_time t) {
    call_start();
    call_keeps_names = true;            // a directory's time isn't remembered
    group_join(GROUP_PLAIN, FS_EXT4_RESERVE_INODE);
    int r = ext4_inode_mtime_set(MP, ino, t);
    return call_end(group_joined(r, 0), true);
}

// The open group committed, as a call of its own. Too little heap for it: FS_NOMEM with the group
// still open, and an age that had passed starts again, so that fs_background() isn't asked at
// every pass. Before a `reset` it is tried all the same.
static fs_err_t commit_now(bool reset) {
    if (!group_is_open())
        return FS_OK;
    call_start();
    if (!reset && !heap_hold(FS_EXT4_RESERVE_COMMIT)) {
        if (fs_ext4_group_wait_ms() == 0) {
            group_late = true;
            group_since = dev.ticks_ms ? dev.ticks_ms() : 0;
        }
        return call_end(ENOMEM, true);
    }
    return call_end(group_commit(), true);
}

// A sync's last step, after its commit: the card's driver finishes the write it holds open.
// Until then the card may not have programmed the last blocks it was sent, and a sync's promise
// is that they are there when it returns. Also with no group open: an earlier commit, made at
// a limit, may be what the driver still holds. A failure is a write that failed: read-only from
// here, as after any other (decision 32).
static fs_err_t commit_and_flush(bool reset) {
    fs_err_t err = commit_now(reset);
    if (err != FS_OK || !dev.flush || dev.flush())
        return err;
    if (dev.bd && !dev.bd->write_error)
        dev.bd->write_error = EIO;
    go_read_only(FS_EXT4_RO_WRITE_ERROR);
    return FS_IO;
}

// --- files ----------------------------------------------------------------------------------

// The background removal's, below.
static int inode_reach(uint32_t ino, uint64_t to, uint64_t *mapped, uint64_t *size,
                       uint32_t *links, bool *fixed, uint64_t *step);
static int long_removal(uint32_t ino, bool *is_long);
static fs_err_t swap_empty(uint32_t old);
static size_t name_hold(uint32_t dir, const char *name, bool is_mkdir);
static fs_err_t cut_step(uint32_t ino);
static fs_err_t cut_steps(ext4_file *f, uint64_t to);
static fs_err_t cut_path_steps(void);

// What a create by `who` gives its inode, in lwext4's terms (ext4_fopen_owned()).
static struct ext4_inode_owner made_by(const fs_cred_t *who, bool dir, unsigned flags) {
    fs_owner_t o = fs_made_owner(who, dir, flags);
    return (struct ext4_inode_owner){ .uid = o.uid, .gid = o.gid, .mode = o.mode };
}

static fs_err_t e_open(fs_file_store_t *s, const fs_cred_t *who, const char *path,
                       unsigned flags, fs_key_t *key) {
    e4_file_t *h = hfile(s);
    memset(h, 0, sizeof *h);
    at_t at;
    bool may_write = flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    fs_err_t err = walk(who, path, path_a, &at, may_write);
    if (err != FS_OK)
        return err;
    if (at.origin)
        return FS_INVAL;
    if (at.ino) {
        if (at.type == EXT4_DE_DIR)
            return FS_ISDIR;
        if (at.type != EXT4_DE_REG_FILE)
            return FS_INVAL;                    // a link or a special file (§4.7)
        if (flags & FS_O_EXCL)
            return FS_EXIST;
        // The test comes before anything is changed: a truncating open empties nothing it is
        // refused (permissions.md §4).
        err = file_access(who, &at, flags);
        if (err == FS_OK)
            err = is_a_file(at.ino, flags & (FS_O_WRITE | FS_O_TRUNC));
        if (err != FS_OK)
            return err;
    } else if (!(flags & FS_O_CREATE)) {
        return FS_NOENT;
    } else if (at.dir_only) {
        return FS_ISDIR;                        // a file can't be made with a '/' after it
    } else {
        own_t d = {0};
        err = dir_access(who, at.parent, FS_ACC_W | FS_ACC_X, &d);
        if (err != FS_OK)
            return err;
    }
    bool truncates = at.ino && (flags & FS_O_TRUNC);
    if (ro && ((flags & FS_O_WRITE) || truncates || !at.ino))
        return FS_ROFS;
    bool in_place = truncates;
    if (truncates) {
        bool is_long = false;
        call_start();
        err = call_end(long_removal(at.ino, &is_long), true);
        if (err == FS_OK && is_long) {
            err = swap_empty(at.ino);
            if (err == FS_NOSPC && !ro) {       // a full card: one step makes the room
                err = cut_step(at.ino);
                if (err == FS_OK)
                    err = swap_empty(at.ino);
            }
        }
        if (err == FS_OK && is_long)
            in_place = false;                   // path_a names an empty file now
        else if (err != FS_OK && (err != FS_NOSPC || ro))
            return err;
        // FS_NOSPC: still no room for a second inode, so the file is cut in the call; unless the
        // refusal came partway through a transaction and left the card read-only.
    }
    if (in_place) {
        err = cut_path_steps();                 // all but the last step, which the open makes
        if (err != FS_OK)
            return err;
    }
    int of = !(flags & FS_O_WRITE) ? O_RDONLY : (flags & FS_O_READ) ? O_RDWR : O_WRONLY;
    if (!at.ino)
        of |= O_CREAT;                          // its directory is there: walk() saw it
    if (in_place)
        of |= O_TRUNC;                          // its own transactions, after the group's commit
    struct ext4_walk_from from = { 0 };
    if (!at.ino)
        from = from_parent(path_a, &at);
    call_start();
    if (!at.ino) {
        call_keeps_names = true;
        call_hold = name_hold(at.parent, path_a + at.name, false);
        group_join(GROUP_ALLOCS, FS_EXT4_RESERVE_JOIN);  // a create joins; an emptying open doesn't
    }
    struct ext4_inode_owner owner = made_by(who, false, flags);
    // A file that is there and stays as it is: by the inode walk() found, not by a second walk.
    int r = at.ino && !truncates ? ext4_fopen_inode(&h->f, MP, at.ino, of)
                                 : ext4_fopen_from(&h->f, path_a, of, &owner,
                                                   at.ino ? NULL : &from);
    if (!at.ino)
        r = group_joined(r, 0);
    err = call_end(r, !at.ino || truncates);
    if (err == FS_OK) {
        call_start();
        err = call_end(inode_info(h->f.inode, &h->gen, NULL, NULL), false);
    }
    if (err != FS_OK) {
        if (h->f.mp)
            ext4_fclose(&h->f);
        return err;
    }
    if (flags & FS_O_APPEND)
        h->f.fpos = h->f.fsize;                 // once, here: not at each write
    // Made or emptied: stamped at its close. Not one made by a handle that only reads: it has its
    // time from being made, and by the close somebody may have removed it and its inode be another's.
    h->written = truncates || (!at.ino && (flags & FS_O_WRITE));
    *key = (fs_key_t){ h->f.inode, h->gen };
    return FS_OK;
}

static fs_err_t e_read(fs_file_store_t *s, void *buf, size_t n, size_t *got) {
    e4_file_t *h = hfile(s);
    size_t rc = 0;
    call_start();
    int r = ext4_fread(&h->f, buf, n, &rc);
    *got = rc;
    return call_end(r, false);
}

// The caller's buffer goes to lwext4 in one call (§9.2), or, where one transaction can't hold all
// the blocks it takes (write_room_hook()), in several, each a transaction's worth. A full card
// writes what fits: FS_NOSPC. A step that fails leaves what the ones before it wrote.
static fs_err_t write_steps(e4_file_t *h, const char *buf, size_t n, size_t *put) {
    fs_err_t err;
    size_t wc, reserve = FS_EXT4_RESERVE_WRITE;
    bool again;
    *put = 0;
    do {
        call_start();
        call_keeps_names = true;
        group_join(GROUP_ALLOCS, reserve);
        wc = write_needs = 0;
        write_allowed = false;
        int r = ext4_fwrite(&h->f, buf + *put, n - *put, &wc);
        r = group_joined(r, wc);
        *put += wc;
        if (wc)
            h->written = true;
        err = call_end(r, true);
        // The first block needs more than was asked for: nothing is changed yet, so once more with
        // the figure asked at the start, the group before it committed.
        again = err == FS_NOMEM && !wc && write_needs > reserve;
        reserve = again ? write_needs : FS_EXT4_RESERVE_WRITE;
    } while (again || (err == FS_OK && wc && *put < n));
    return err == FS_OK && *put < n ? FS_NOSPC : err;
}

static fs_err_t e_write(fs_file_store_t *s, const void *buf, size_t n, size_t *put) {
    *put = 0;
    return ro ? FS_ROFS : write_steps(hfile(s), buf, n, put);
}

// Zeros from the end of the file to `pos`, a block at a time.
static fs_err_t extend(e4_file_t *h, uint64_t pos) {
    if (ro)
        return FS_ROFS;
    size_t chunk = block_size ? block_size : 4096;
    void *zeros = ext4_user_calloc(1, chunk);
    if (!zeros)
        return FS_NOMEM;
    uint64_t was = h->f.fpos;
    h->f.fpos = h->f.fsize;
    fs_err_t err = FS_OK;
    while (err == FS_OK && h->f.fpos < pos) {
        uint64_t left = pos - h->f.fpos;
        size_t n = left < chunk ? (size_t)left : chunk, wc;
        err = write_steps(h, zeros, n, &wc);
    }
    ext4_user_free(zeros);
    if (err != FS_OK)
        h->f.fpos = was;                        // a failed seek leaves the position
    return err;
}

static bool writes(const e4_file_t *h) {
    return h->f.flags & (O_WRONLY | O_RDWR);
}

// The file's size. A handle that only reads asks the inode, as ext4_fread() does, since another
// handle may have written since; it falls back on the size it knows if the inode can't be read.
static uint64_t size_now(const e4_file_t *h) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (writes(h) || !fs)
        return h->f.fsize;
    struct ext4_inode_ref ref;
    if (ext4_fs_get_inode_ref(fs, h->f.inode, &ref) != EOK)
        return h->f.fsize;
    uint64_t size = h->f.fsize;
    if (ext4_inode_get_generation(ref.inode) == h->gen)
        size = ext4_inode_get_size(&fs->sb, ref.inode);
    ext4_fs_put_inode_ref(&ref);
    return size;
}

static fs_err_t e_seek(fs_file_store_t *s, uint64_t pos) {
    e4_file_t *h = hfile(s);
    h->f.fsize = size_now(h);
    if (pos <= h->f.fsize) {
        h->f.fpos = pos;
        return FS_OK;
    }
    if (!writes(h)) {
        h->f.fpos = h->f.fsize;                 // open to read: it stops at the end
        return FS_OK;
    }
    return extend(h, pos);
}

static uint64_t e_tell(const fs_file_store_t *s) {
    return chfile(s)->f.fpos;
}

static uint64_t e_size(const fs_file_store_t *s) {
    return size_now(chfile(s));
}

static fs_err_t e_file_id(const fs_file_store_t *s, fs_id_t *id) {
    const e4_file_t *h = chfile(s);
    *id = (fs_id_t){ h->f.inode, h->gen };
    return FS_OK;
}

static fs_err_t e_fstat(const fs_file_store_t *s, fs_stat_t *st) {
    const e4_file_t *h = chfile(s);
    call_start();
    fs_err_t err = call_end(fill_stat(h->f.inode, st), false);
    if (err == FS_OK)
        st->size = size_now(h);
    return err;
}

// A cut that would free blocks more than one step (FS_EXT4_STEP) past the position is FS_INVAL
// (#1297, decision 2 of 2026-12-14): lwext4 frees them in the call, about 40 ms a megabyte. An
// emptying open swaps the inode instead (swap_empty()); a cut keeps the file's identity, so it
// can't. Only SFTP's setstat size asks for a large one.
static fs_err_t e_truncate(fs_file_store_t *s) {
    e4_file_t *h = hfile(s);
    if (ro)
        return FS_ROFS;
    if (h->f.fpos >= size_now(h))
        return FS_OK;                           // nothing cut: no change to stamp, as FatFs did
    uint64_t mapped = 0, size = 0, step = 0;
    uint32_t links = 0;
    bool fixed = false;
    call_start();
    fs_err_t err = call_end(inode_reach(h->f.inode, h->f.fpos, &mapped, &size, &links, &fixed,
                                        &step), false);
    if (err != FS_OK)
        return err;
    if (mapped > h->f.fpos && mapped - h->f.fpos > FS_EXT4_STEP)
        return FS_INVAL;
    h->written = true;
    err = cut_steps(&h->f, h->f.fpos);
    if (err != FS_OK)
        return err;
    call_start();
    call_reserve = FS_EXT4_RESERVE_JOIN;        // as cut_steps()'s
    int r = ext4_ftruncate(&h->f, h->f.fpos);
    return call_end(r, true);
}

// With the cache writing through (decision 12) every write is on the card when its call
// returns; a sync stamps the file's time.
// A sync commits the whole group, this handle's part and every other's (decision 40), also
// when this handle has nothing to stamp: its writes may be in the group, synced or not. Then
// the driver finishes its write (commit_and_flush()).
static fs_err_t e_sync(fs_file_store_t *s) {
    e4_file_t *h = hfile(s);
    if (ro)
        return h->written ? FS_ROFS : FS_OK;
    if (h->written) {
        fs_err_t err = stamp(h->f.inode, time_hook());
        if (err != FS_OK)
            return err;
        h->written = false;
    }
    return commit_and_flush(false);
}

// fs_sync_all(): the same with no handle. Read-only after an error, nothing more reaches the
// card, and the caller is told so.
static fs_err_t e_sync_all(bool reset) {
    if (!mounted)
        return FS_NOCARD;
    if (ro)
        return FS_ROFS;
    return commit_and_flush(reset);
}

// A close's stamp(), and e_set_open()'s: `what` is lwext4's EXT4_STAMP_MTIME for the time `t`, and for a close
// that gives the file a mode EXT4_STAMP_MODE with its bits. One write of the inode has both.
static fs_err_t close_stamp(uint32_t ino, uint32_t what, struct ext4_time t) {
    call_start();
    call_keeps_names = true;
    group_join(GROUP_PLAIN, FS_EXT4_RESERVE_INODE);
    int r = ext4_inode_stamp(MP, ino, t, what);
    return call_end(group_joined(r, 0), true);
}

static fs_err_t e_set_open(fs_file_store_t *s, const fs_time_t *mtime, unsigned mode) {
    e4_file_t *h = hfile(s);
    struct ext4_time t = { 0 };
    uint32_t what = mode != FS_CLOSE_KEEPS_MODE ? EXT4_STAMP_MODE | (mode & 07777) : 0;
    if (mtime && !time_held(*mtime, &t))
        return FS_INVAL;
    if (mtime)
        what |= EXT4_STAMP_MTIME;
    if (ro)
        return FS_ROFS;
    fs_err_t err = what ? close_stamp(h->f.inode, what, t) : FS_OK;
    if (err == FS_OK && mtime)
        h->written = false;
    return err;
}

// While read-only, a written handle stamps nothing: it closes, and says FS_ROFS (§4.4). So does
// one that was to get a mode (fs_close_as()): the time and the mode are one write of the inode
// (close_stamp()), in the group the file's other changes are in, or neither is made.
static fs_err_t e_close(fs_file_store_t *s, const fs_time_t *mtime, unsigned mode) {
    e4_file_t *h = hfile(s);
    struct ext4_time t;
    bool given = mtime && time_held(*mtime, &t);
    uint32_t what = given || h->written ? EXT4_STAMP_MTIME : 0;
    if (mode != FS_CLOSE_KEEPS_MODE)
        what |= EXT4_STAMP_MODE | (mode & 07777);
    fs_err_t err = FS_OK;
    if (what) {
        if (ro)
            err = FS_ROFS;
        else
            err = close_stamp(h->f.inode, what, given ? t : time_hook());
    }
    // In the mode where closes commit, a closed file is on the card (decision 36).
    if (group.mode == FS_EXT4_GROUP_CLOSE && !ro && writes(h)) {
        fs_err_t ce = commit_now(false);
        if (err == FS_OK)
            err = ce;
    }
    ext4_fclose(&h->f);
    h->written = false;
    return err;
}

// --- names and directories ------------------------------------------------------------------

static fs_err_t e_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, false);
    if (err != FS_OK)
        return err;
    if (!at.ino)
        return FS_NOENT;
    call_start();
    err = call_end(fill_stat(at.ino, st), false);
    if (err == FS_OK && !at.origin)
        strcpy(st->name, path_a + at.name);
    return err;
}

static fs_err_t e_opendir(fs_dir_store_t *s, const fs_cred_t *who, const char *path) {
    e4_dir_t *d = hdir(s);
    memset(d, 0, sizeof *d);
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, false);
    if (err != FS_OK)
        return err;
    if (!at.ino)
        return FS_NOPATH;                // "no such directory", as FatFs said
    if (at.type != EXT4_DE_DIR)
        return FS_NOTDIR;
    if (who) {                           // a listing gives sizes and dates: read and execute
        own_t o = {0};
        call_start();
        err = call_end(inode_own(at.ino, &o), false);
        if (err == FS_OK && !fs_access_ok(who, o.uid, o.gid, o.mode, true, FS_ACC_R | FS_ACC_X))
            err = FS_ACCES;
        if (err != FS_OK)
            return err;
    }
    call_start();
    err = call_end(inode_info(at.ino, &d->gen, NULL, NULL), false);
    if (err == FS_OK)
        d->ino = at.ino;
    return err;
}

// The directory handle's directory, still the one opened: FS_STALE once it is removed (its
// inode freed, or taken by another file).
static fs_err_t dir_same(const e4_dir_t *d) {
    uint32_t gen = 0, links = 0, mode = 0;
    call_start();
    fs_err_t err = call_end(inode_info(d->ino, &gen, &links, &mode), false);
    if (err != FS_OK)
        return err;
    if (gen != d->gen || !links || (mode & EXT4_INODE_MODE_TYPE_MASK) != EXT4_INODE_MODE_DIRECTORY)
        return FS_STALE;
    return FS_OK;
}

// An entry's kind as its directory says it: false for a type it doesn't say (EXT4_DE_UNKNOWN).
static bool kind_of_entry(uint8_t type, uint8_t *kind) {
    switch (type) {
    case EXT4_DE_REG_FILE: *kind = FS_KIND_FILE; return true;
    case EXT4_DE_DIR:      *kind = FS_KIND_DIR;  return true;
    case EXT4_DE_SYMLINK:  *kind = FS_KIND_LINK; return true;
    case EXT4_DE_CHRDEV:
    case EXT4_DE_BLKDEV:
    case EXT4_DE_FIFO:
    case EXT4_DE_SOCK:     *kind = FS_KIND_OTHER; return true;
    }
    return false;
}

static fs_err_t e_readdir(fs_dir_store_t *s, fs_stat_t *st, bool names) {
    e4_dir_t *d = hdir(s);
    st->name[0] = 0;
    fs_err_t err = dir_same(d);
    if (err != FS_OK || d->ended)
        return err;
    for (int steps = 0;;) {
        bool first = d->pos == 0;
        uint32_t major = first ? 0 : (uint32_t)((d->pos - 1) >> 32);
        uint32_t minor = first ? 0 : (uint32_t)(d->pos - 1);
        uint32_t ino = d->last_ino;
        uint8_t type = 0;
        call_start();
        int r = ext4_dir_entry_after(MP, d->ino, first, &major, &minor, &ino, &type, st->name);
        if (r == ENOENT) {
            st->name[0] = 0;
            d->ended = true;
            return call_end(EOK, false);        // the end, and it stays the end
        }
        const bool on = r == EAGAIN && ++steps < EMPTY_STEPS;     // only empty blocks up to here
        if (r == EAGAIN)
            r = on ? EOK : EIO;
        err = call_end(r, false);
        if (err != FS_OK) {
            st->name[0] = 0;
            return err;
        }
        d->pos = ((uint64_t)major << 32 | minor) + 1;
        d->last_ino = ino;
        if (on) {
            empty_step();
            continue;
        }
        if (!strcmp(st->name, ".") || !strcmp(st->name, "..") || !fs_name_listable(st->name) ||
            (d->ino == ROOT_INO && !strcmp(st->name, RM_NAME)))
            continue;
        if (names && kind_of_entry(type, &st->kind))
            return FS_OK;
        call_start();
        err = call_end(fill_stat(ino, st), false);
        if (err != FS_OK)
            st->name[0] = 0;
        return err;
    }
}

// The directory's own space: its blocks.
static uint64_t e_dir_size(const fs_dir_store_t *s) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return 0;
    const e4_dir_t *d = chdir_(s);
    struct ext4_inode_ref ref;
    if (ext4_fs_get_inode_ref(fs, d->ino, &ref) != EOK)
        return 0;
    uint64_t size = 0;                          // a stale handle's directory has none (dir_same())
    if (ext4_inode_get_generation(ref.inode) == d->gen && ext4_inode_get_links_cnt(ref.inode) &&
        ext4_inode_is_type(&fs->sb, ref.inode, EXT4_INODE_MODE_DIRECTORY))
        size = ext4_inode_get_size(&fs->sb, ref.inode);
    ext4_fs_put_inode_ref(&ref);
    return size;
}

static fs_err_t e_dir_id(const fs_dir_store_t *s, fs_id_t *id) {
    *id = (fs_id_t){ chdir_(s)->ino, chdir_(s)->gen };
    return FS_OK;
}

static uint64_t e_dir_tell(const fs_dir_store_t *s) {
    return chdir_(s)->pos;
}

// Any value is a place: the listing goes on after the key it names, every entry with that key
// passed over (a key is 64 bits of hash: two names that share one are left to chance).
static fs_err_t e_dir_seek(fs_dir_store_t *s, uint64_t pos) {
    e4_dir_t *d = hdir(s);
    d->pos = pos;
    d->last_ino = pos ? UINT32_MAX : 0;
    d->ended = false;
    return FS_OK;
}

static fs_err_t e_closedir(fs_dir_store_t *s) {
    memset(hdir(s), 0, sizeof(e4_dir_t));
    return FS_OK;
}

// What a call that puts `name` into directory `dir` may take of the heap (fs_ext4.h): a mkdir, or
// a create or a rename. What can't be told counts as the most.
static size_t name_hold(uint32_t dir, const char *name, bool is_mkdir) {
    const size_t grow = is_mkdir ? FS_EXT4_HOLD_MKDIR_GROW : FS_EXT4_HOLD_GROW;
    struct ext4_fs *fs = ext4_mount_fs(MP);
    struct ext4_inode_ref ref;
    if (!fs || ext4_fs_get_inode_ref(fs, dir, &ref) != EOK)
        return grow;
    bool index_full = false;
    bool fits = ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_INDEX)
                    ? ext4_dir_dx_name_fits(&ref, name, (uint32_t)strlen(name), &index_full)
                    : ext4_dir_plain_has_room(&ref, (uint32_t)strlen(name));
    // A split adds a block at the directory's end: the blocks its extent tree may take for that.
    uint32_t tree = 0;
    uint64_t end = ext4_inode_get_size(&fs->sb, ref.inode) / block_size;
    // One without an index gets it when its only block is full: counted as an index that grows. A
    // mkdir there was measured at 83,624 bytes, 344 under what is held for a split alone.
    if (!fits && end == 1)
        index_full = true;
    int r = fits ? EOK : ext4_extent_new_blocks(&ref, (ext4_lblk_t)end, &tree);
    // Each lookup in a tree of more than one level under the inode reads that many blocks more.
    size_t deep = 0;
    if (ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_EXTENTS)) {
        uint32_t depth = ext4_extent_depth(ref.inode);
        if (depth > EXT4_EXTENT_TREE_MAX)
            r = EIO;                            // damage
        else if (depth > 1)
            deep = (depth - 1) * FS_EXT4_HOLD_LEVEL;
    } else if (!fits) {
        r = ENOTSUP;                            // another system's: not measured
    }
    if (ext4_fs_put_inode_ref(&ref) != EOK || r != EOK)
        return grow;
    uint32_t more = tree + index_full;
    if (more)
        return grow + deep + (more - 1) * FS_EXT4_RESERVE_TREE;
    if (is_mkdir)
        return deep + (fits ? FS_EXT4_HOLD_NAME : FS_EXT4_HOLD_MKDIR_SPLIT);
    return fits && !deep ? 0 : deep + FS_EXT4_HOLD_NAME;    // 0: its reserve is enough (call_needs())
}

static fs_err_t e_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, true);
    if (err != FS_OK)
        return err;
    if (at.ino)
        return FS_EXIST;
    if (!at.origin) {
        own_t d = {0};
        err = dir_access(who, at.parent, FS_ACC_W | FS_ACC_X, &d);
        if (err != FS_OK)
            return err;
    }
    if (ro)
        return FS_ROFS;
    call_start();
    call_hold = name_hold(at.parent, path_a + at.name, true);
    group_join(GROUP_ALLOCS, FS_EXT4_RESERVE_JOIN);
    struct ext4_inode_owner owner = made_by(who, true, flags);
    return call_end(group_joined(ext4_dir_mk_owned(path_a, &owner), 0), true);
}

// Whether directory `ino` has an entry besides "." and "..".
static fs_err_t dir_empty(uint32_t ino) {
    bool empty = false;
    uint64_t pos = 0;
    for (int steps = 0; steps < EMPTY_STEPS; steps++) {
        call_start();
        const int r = ext4_dir_is_empty(MP, ino, &pos, &empty);
        fs_err_t err = call_end(r == EAGAIN ? EOK : r, true);       // a call that writes
        if (err != FS_OK || r == EOK)
            return err != FS_OK ? err : empty ? FS_OK : FS_NOTEMPTY;
        empty_step();
    }
    return FS_CORRUPT;                          // nothing was changed: the card stays writable
}

// --- the background removal (decision 29) ---------------------------------------------------

// The bytes an inode's blocks reach to (ext4_fs_mapped_end()), its size and its link count;
// `fixed` when its flags (append-only, immutable: set by another system) keep it from being cut;
// `step`, the size the first step of a cut to size `to` leaves (ext4_fs_truncate_step()), `to` when
// one step does it.
static __attribute__((noinline)) int inode_reach(uint32_t ino, uint64_t to, uint64_t *mapped,
                                                 uint64_t *size, uint32_t *links, bool *fixed,
                                                 uint64_t *step) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return ENODEV;
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(fs, ino, &ref);
    if (r != EOK)
        return r;
    *size = ext4_inode_get_size(&fs->sb, ref.inode);
    *links = ext4_inode_get_links_cnt(ref.inode);
    *fixed = ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_APPEND) ||
             ext4_inode_has_flag(ref.inode, EXT4_INODE_FLAG_IMMUTABLE);
    uint64_t end = 0;
    r = ext4_inode_is_type(&fs->sb, ref.inode, EXT4_INODE_MODE_FILE)
            ? ext4_fs_mapped_end(&ref, &end) : EOK;
    *step = to;
    if (r == EOK)
        r = ext4_fs_truncate_step(&ref, to, step);
    *mapped = end * block_size;
    int put = ext4_fs_put_inode_ref(&ref);
    return r != EOK ? r : put;
}

// Whether removing file `ino` takes more than one step: a file with this one name whose blocks
// reach past FS_EXT4_STEP or lie in more block groups than a step takes. One whose flags keep it
// from being cut isn't: lwext4 refuses its removal in the call, as before, rather than queueing
// what no step could remove. Inside the caller's call_start().
static int long_removal(uint32_t ino, bool *is_long) {
    uint64_t mapped = 0, size = 0;
    uint32_t links = 0;
    bool fixed = false;
    uint64_t step = 0;
    int r = inode_reach(ino, 0, &mapped, &size, &links, &fixed, &step);
    *is_long = r == EOK && links == 1 && !fixed && (step || mapped > FS_EXT4_STEP);
    return r;
}

// The removal directory's inode, made if it is missing; a name there that isn't a directory is
// damage (only the backend makes it).
static fs_err_t rm_dir(uint32_t *dir) {
    uint8_t type = 0;
    call_start();
    int r = lookup(NULL, ROOT_INO, RM_NAME, sizeof RM_NAME - 1, dir, &type);
    if (r == ENOENT) {
        call_hold = name_hold(ROOT_INO, RM_NAME, true);
        fs_err_t err = call_end(ext4_dir_mk(RM_DIR), true);
        if (err != FS_OK)
            return err;
        call_start();
        r = lookup(NULL, ROOT_INO, RM_NAME, sizeof RM_NAME - 1, dir, &type);
    }
    if (r == EOK && type != EXT4_DE_DIR)
        r = EIO;
    return call_end(r, true);
}

// A free name in the removal directory `dir`, into `buf` (RM_PATH_MAX bytes).
static fs_err_t rm_free_name(uint32_t dir, char *buf) {
    static const char head[] = RM_DIR "/";
    for (;;) {
        char digits[11];
        size_t n = 0;
        for (uint32_t v = rm_seq++; n == 0 || v; v /= 10)
            digits[n++] = (char)('0' + v % 10);
        memcpy(buf, head, sizeof head - 1);
        for (size_t i = 0; i < n; i++)
            buf[sizeof head - 1 + i] = digits[n - 1 - i];
        buf[sizeof head - 1 + n] = 0;
        uint32_t ino = 0;
        uint8_t type = 0;
        call_start();
        int r = lookup(NULL, dir, buf + sizeof head - 1, n, &ino, &type);
        if (r == ENOENT)
            return call_end(EOK, true);
        if (r != EOK)
            return call_end(r, true);
    }
}

// `path_a`, a file of one name or an empty directory with more than one step to free, to the
// removal directory.
// FS_NOSPC: no room for its name there (a full card); nothing was changed.
static fs_err_t to_background(void) {
    char to[RM_PATH_MAX];
    uint32_t dir = 0;
    fs_err_t err = rm_dir(&dir);
    if (err == FS_OK)
        err = rm_free_name(dir, to);
    if (err != FS_OK)
        return err;
    call_start();
    call_hold = name_hold(dir, to + sizeof RM_DIR, false);
    err = call_end(ext4_frename(path_a, to), true);
    if (err == FS_OK)
        rm_pending = true;
    return err;
}

// An inode's mode, owner and modification time, as swap_empty() copies them.
static __attribute__((noinline)) int inode_attrs(uint32_t ino, uint32_t *mode, uint32_t *uid,
                                                 uint32_t *gid, struct ext4_time *mtime) {
    struct ext4_fs *fs = ext4_mount_fs(MP);
    if (!fs)
        return ENODEV;
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(fs, ino, &ref);
    if (r != EOK)
        return r;
    *mode = ext4_inode_get_mode(&fs->sb, ref.inode);
    *uid = ext4_inode_get_uid(ref.inode);
    *gid = ext4_inode_get_gid(ref.inode);
    *mtime = ext4_inode_get_modif_time(&fs->sb, ref.inode);
    return ext4_fs_put_inode_ref(&ref);
}

// An empty file at `path` with `owner`'s owner and mode, its inode into *ino. Apart, so that its
// ext4_file (about 100 bytes) isn't on the stack beside the replace.
// In the removal directory `dir`.
static __attribute__((noinline)) fs_err_t make_empty(uint32_t dir, const char *path, uint32_t *ino,
                                                     const struct ext4_inode_owner *owner) {
    ext4_file f;
    call_start();
    call_hold = name_hold(dir, path + sizeof RM_DIR, false);
    int r = ext4_fopen_owned(&f, path, O_WRONLY | O_CREAT, owner);
    if (r == EOK) {
        *ino = f.inode;
        r = ext4_fclose(&f);
    }
    return call_end(r, true);
}

// `path_a`, file `old` of one name with more than one step to free, emptied without cutting it
// (#1297, decision 2 of 2026-12-14): a new empty file is made in the removal directory, given
// `old`'s mode, owner and modification time, and renamed over `path_a` in one transaction
// (ext4_frename_replace()), which moves `old` into the removal directory for fs_background() to
// cut. The file's identity changes (a new inode): the caller's open gives the new key. What
// isn't copied: atime and creation time, inode flags, extended attributes (SOS writes none), and
// the directory's time moves, as for any rename. If the open then fails, the file stays empty
// with the old time, as an in-place cut that failed partway leaves it cut. Bounded:
// a few small transactions, whatever the file's size. FS_NOSPC: no room for the new inode or a
// name (a full card); `path_a` is as it was. A failure after the new file was made leaves it in
// the removal directory, where the background removes it.
static fs_err_t swap_empty(uint32_t old) {
    char made[RM_PATH_MAX], to[RM_PATH_MAX];
    uint32_t dir = 0, mode = 0, uid = 0, gid = 0;
    struct ext4_time mtime = { 0 };
    call_start();
    fs_err_t err = call_end(inode_attrs(old, &mode, &uid, &gid, &mtime), true);
    if (err == FS_OK)
        err = rm_dir(&dir);
    if (err == FS_OK)
        err = rm_free_name(dir, made);
    if (err != FS_OK)
        return err;
    uint32_t ino = 0;
    struct ext4_inode_owner owner = { .uid = uid, .gid = gid, .mode = mode & 01777 };
    err = make_empty(dir, made, &ino, &owner);         // made with old's owner and mode
    if (err != FS_OK)
        return err;
    rm_pending = true;
    // A transaction each, a call each: a refusal at the start of one leaves a whole file in the
    // removal directory, which is no harm done.
    call_start();
    err = call_end(ext4_inode_mtime_set(MP, ino, mtime), true);
    if (err == FS_OK)
        err = rm_free_name(dir, to);
    if (err != FS_OK)
        return err;
    call_start();
    call_hold = name_hold(dir, to + sizeof RM_DIR, false);
    return call_end(ext4_frename_replace(made, path_a, to), true);
}

// Whether directory `ino`'s removal takes more than one step: lwext4 removes one in a single
// transaction, so such a one is moved to the removal directory first, whole, and shortened there,
// where no name can be looked up in it (ext4_dir_cut()). On a full card the move is FS_NOSPC, and
// so is the removal. One whose flags keep it from being cut is FS_ACCES, before anything changes.
static fs_err_t dir_far(uint32_t ino, bool *far) {
    uint64_t mapped = 0, size = 0, step = 0;
    uint32_t links = 0;
    bool fixed = false;
    call_start();
    fs_err_t err = call_end(inode_reach(ino, 0, &mapped, &size, &links, &fixed, &step), true);
    *far = err == FS_OK && step > 0;
    return err == FS_OK && fixed ? FS_ACCES : err;
}

static fs_err_t e_remove(const fs_cred_t *who, const char *path) {
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, true);
    if (err != FS_OK)
        return err;
    if (at.origin)
        return FS_INVAL;
    if (!at.ino)
        return FS_NOENT;
    err = entry_taken(who, &at);
    if (err != FS_OK)
        return err;
    if (ro)
        return FS_ROFS;
    if (at.type == EXT4_DE_DIR) {
        err = dir_empty(at.ino);
        if (err != FS_OK)
            return err;
        bool far = false;
        err = dir_far(at.ino, &far);
        if (err != FS_OK || far)
            return err != FS_OK ? err : to_background();
        call_start();
        group_join(GROUP_FREES, FS_EXT4_RESERVE);   // it holds two blocks before it asks
        return call_end(group_joined(ext4_dir_rm(path_a), 0), true);
    }
    bool is_long = false;
    call_start();
    err = call_end(long_removal(at.ino, &is_long), true);
    if (err != FS_OK)
        return err;
    if (is_long) {
        err = to_background();
        if (err == FS_NOSPC && !ro) {           // a full card: one step makes the room
            err = cut_step(at.ino);
            if (err == FS_OK)
                err = to_background();
        }
        if (err != FS_NOSPC || ro)
            return err;
        // Still no name to spare (no inode for the directory): the file goes in this call.
        err = cut_path_steps();
        if (err != FS_OK)
            return err;
    }
    struct ext4_walk_from from = from_parent(path_a, &at);
    call_start();
    call_keeps_names = true;                        // a file's name goes, no directory's
    call_hold = is_long ? FS_EXT4_HOLD_NAME : 0;    // its extent tree goes too
    group_join(GROUP_FREES, FS_EXT4_RESERVE_JOIN);
    return call_end(group_joined(ext4_fremove_from(path_a, &from), 0), true);
}

// `path_a` onto `path_b`, whose file (`displaced`, a file: the caller checked) moves to the
// removal directory in the same transaction. That one joins the open group, which mostly holds the
// new file, and is committed before the answer: a replace that returned is on the card. Failing
// after its first change it takes the open group with it, as any call that joins. To join a group that
// is open, the heap must hold the call and a commit on top: nothing of the group can be undone once
// they begin. Without the room lwext4 commits the group at the replace's start, or refuses the call
// (group_hook()). (A margin: no case was found that needs it.)
//
// A file of one step or less is then removed in this call, in the next group, as e_remove() does;
// a refusal there leaves it to fs_background(). Not in the replace's group: a removal refused there
// would take the rename with it, and the card's writing. The rename stands and is FS_OK whatever
// that removal met, even an error that made the card read-only: the caller's next write hears
// it. On a full card the replace is FS_NOSPC, where a plain rename would go through: both names
// need room (ext4_room_to_add()).
static fs_err_t replace_file(uint32_t displaced) {
    char to[RM_PATH_MAX];
    uint32_t dir = 0;
    fs_err_t err = rm_dir(&dir);
    if (err == FS_OK)
        err = rm_free_name(dir, to);
    if (err != FS_OK)
        return err;
    call_start();
    call_hold = name_hold(dir, to + sizeof RM_DIR, false);
    int r;
    if (group_is_open() && !heap_hold(call_needs() + FS_EXT4_RESERVE_COMMIT)) {
        r = ext4_frename_replace(path_a, path_b, to);
    } else {
        group_join(GROUP_ALLOCS, FS_EXT4_RESERVE);
        r = group_joined(ext4_frename_replace(path_a, path_b, to), 0);
        if (r == EOK)
            r = group_commit();
    }
    // On the card, though the driver may hold a write open (sdcard.c, card_sync()): it isn't the
    // commit's. lwext4 writes the commit's blocks to their places right after it, which ends that
    // write, and the driver asks the card how it went. The open one is the end of those or the
    // journal's superblock: lost, the next mount replays the commit. Whoever lets those
    // writes wait or leaves them out owes a dev.flush() here.
    // Tests: a_commit_outlives_the_open_write, fs_ext4_cuts_replaces.
    err = call_end(r, true);
    if (err != FS_OK)
        return err;
    rm_pending = true;
    bool is_long = false;
    call_start();
    r = long_removal(displaced, &is_long);
    if (r == EOK && !is_long) {
        call_keeps_names = true;                    // a file's name goes, no directory's
        group_join(GROUP_FREES, FS_EXT4_RESERVE);    // it lies in two block groups at most
        r = group_joined(ext4_fremove(to), 0);
    }
    (void)call_end(r, true);
    return FS_OK;
}

// Onto a name that is there: FS_EXIST, unless it is the same file, or FS_RENAME_REPLACE asks
// for a file to replace a file (decision 29). A directory into itself: FS_INVAL, as Linux says.
static fs_err_t rename_(const fs_cred_t *who, const char *from, const char *to, bool replace) {
    at_t a, b;
    fs_err_t err = walk(who, from, path_a, &a, true);
    if (err != FS_OK)
        return err;
    if (a.origin)
        return FS_INVAL;
    if (!a.ino)
        return FS_NOENT;
    err = walk(who, to, path_b, &b, true);
    if (err != FS_OK)
        return err;
    if (b.origin)
        return b.ino == a.ino ? FS_INVAL : FS_EXIST;
    if (b.ino && b.ino == a.ino)
        return !strcmp(path_a, path_b) || replace ? FS_OK : FS_EXIST;
    if (b.ino && !replace)
        return FS_EXIST;
    // The test of permissions.md §4, before anything moves: the source's directory and the
    // destination's, write and execute on each, the sticky rule for the entry moved and for one it
    // replaces, and write on a directory that goes to another parent.
    err = entry_taken(who, &a);
    if (err == FS_OK && b.ino)
        err = entry_taken(who, &b);
    if (err == FS_OK && !b.ino) {
        own_t d = {0};
        err = dir_access(who, b.parent, FS_ACC_W | FS_ACC_X, &d);
    }
    if (err == FS_OK && who && a.type == EXT4_DE_DIR && a.parent != b.parent) {
        own_t o = {0};
        call_start();
        err = call_end(inode_own(a.ino, &o), false);
        if (err == FS_OK && !fs_access_ok(who, o.uid, o.gid, o.mode, true, FS_ACC_W))
            err = FS_ACCES;
    }
    if (err != FS_OK)
        return err;
    if (b.ino) {
        // Only a file replaces a file, as Linux has it: onto a directory FS_ISDIR, a directory
        // onto a file FS_NOTDIR; a directory onto a directory stays FS_EXIST.
        if (b.type == EXT4_DE_DIR)
            return a.type == EXT4_DE_DIR ? FS_EXIST : FS_ISDIR;
        if (a.type == EXT4_DE_DIR)
            return FS_NOTDIR;
        if (ro)
            return FS_ROFS;
        return replace_file(b.ino);
    }
    if (b.dir_only && a.type != EXT4_DE_DIR)
        return FS_NOTDIR;                       // a file can't take a name with '/' after it
    size_t la = strlen(path_a);
    if (a.type == EXT4_DE_DIR && !strncmp(path_b, path_a, la) && path_b[la] == '/')
        return FS_INVAL;
    if (ro)
        return FS_ROFS;
    // A plain rename joins: the file it names and the name commit together (decision 41).
    bool file = a.type == EXT4_DE_REG_FILE;
    struct ext4_walk_from a_from = { 0 }, b_from = { 0 };
    if (file) {
        a_from = from_parent(path_a, &a);
        b_from = from_parent(path_b, &b);
    }
    call_start();
    call_keeps_names = dirs_apart(a.ino, a.type);
    call_hold = name_hold(b.parent, path_b + b.name, false);
    group_join(GROUP_ALLOCS, FS_EXT4_RESERVE_JOIN);
    int r = ext4_frename_from(path_a, path_b, file ? &a_from : NULL, file ? &b_from : NULL);
    return call_end(group_joined(r, 0), true);
}

static fs_err_t e_rename(const fs_cred_t *who, const char *from, const char *to) {
    return rename_(who, from, to, false);
}

static fs_err_t e_replace(const fs_cred_t *who, const char *from, const char *to) {
    return rename_(who, from, to, true);
}

// The first file in the removal directory: its inode, into `ino`, and its path, into `path_a`;
// *ino 0 when there is none; `dir`, an empty directory. Left there, so that one entry can't hold up
// the rest: directories with entries (the backend puts none there) and what its flags keep
// from being cut (set since it was queued, by another system). A directory is read whole to see
// that it is empty, once: nothing can be made in it there (rm_empty).
static fs_err_t rm_first(uint32_t *ino, bool *is_dir) {
    *ino = 0;
    *is_dir = false;
    uint32_t dir = 0;
    uint8_t type = 0;
    call_start();
    int r = lookup(NULL, ROOT_INO, RM_NAME, sizeof RM_NAME - 1, &dir, &type);
    if (r == ENOENT || (r == EOK && type != EXT4_DE_DIR))
        return call_end(EOK, false);
    fs_err_t err = call_end(r, true);
    static const char head[] = RM_DIR "/";
    char *name = path_a + sizeof head - 1;
    for (uint64_t off = 0; err == FS_OK;) {
        uint32_t e = 0;
        call_start();
        r = ext4_dir_entry_at(MP, dir, &off, &e, &type, name);
        if (r == ENOENT)
            return call_end(EOK, false);
        err = call_end(r, true);
        if (err != FS_OK || !strcmp(name, ".") || !strcmp(name, "..") ||
            !fs_name_listable(name))             // a name with '/' is no file of /.rm's
            continue;
        bool dir_entry = type == EXT4_DE_DIR;
        if (dir_entry && e != rm_empty) {
            err = dir_empty(e);
            if (err == FS_NOTEMPTY) {
                err = FS_OK;
                continue;
            }
            if (err != FS_OK)
                return err;
            rm_empty = e;
        }
        uint64_t mapped = 0, size = 0, step = 0;
        uint32_t links = 0;
        bool fixed = false;
        call_start();
        err = call_end(inode_reach(e, 0, &mapped, &size, &links, &fixed, &step), true);
        if (err == FS_OK && !fixed) {
            memcpy(path_a, head, sizeof head - 1);
            *ino = e;
            *is_dir = dir_entry;
            return FS_OK;
        }
    }
    return err;
}

// One step of file `ino`, which `path_a` names: cut as far as one transaction may, or `last` set
// and nothing done when that is all it has left. Its blocks may reach past its size (a file another
// system preallocated). Blocks still there past where the step cut are damage no step frees, and
// the card goes read-only (decision 34).
static fs_err_t one_step(uint32_t ino, bool *last) {
    uint64_t mapped = 0, size = 0, step = 0;
    uint32_t links = 0;
    bool fixed = false;
    *last = false;
    call_start();
    fs_err_t err = call_end(inode_reach(ino, 0, &mapped, &size, &links, &fixed, &step), true);
    if (err != FS_OK)
        return err;
    call_start();
    if (links != 1 || !step) {
        *last = true;
        return call_end(EOK, false);
    }
    call_reserve = FS_EXT4_RESERVE_JOIN;        // a step can take more than FS_EXT4_RESERVE
    ext4_file f;
    int r = ext4_fopen2(&f, path_a, O_RDWR);
    if (r == EOK) {
        r = ext4_ftruncate(&f, step);
        int c = ext4_fclose(&f);
        if (r == EOK)
            r = c;
    }
    err = call_end(r, true);
    if (err != FS_OK)
        return err;
    const uint64_t cut = step;
    call_start();
    r = inode_reach(ino, 0, &mapped, &size, &links, &fixed, &step);
    return call_end(r == EOK && mapped > cut ? EIO : r, true);
}

// The steps of a cut of `f` to `to` but the last, each a call of its own: it asks for a step's
// whole reserve, and a refusal between two leaves a shorter file and the card writable. lwext4's
// own steps, inside one call, may ask only for less (trans_hook()).
// Blocks still there past where the last step cut are damage no step frees.
static fs_err_t cut_steps(ext4_file *f, uint64_t to) {
    for (uint64_t last = UINT64_MAX;;) {
        uint64_t mapped = 0, size = 0, step = 0;
        uint32_t links = 0;
        bool fixed = false;
        call_start();
        fs_err_t err = call_end(inode_reach(f->inode, to, &mapped, &size, &links, &fixed, &step),
                                true);
        if (err != FS_OK || fixed)
            return err;
        if (mapped > last) {
            call_start();
            return call_end(EIO, true);
        }
        if (step <= to)
            return FS_OK;
        last = step;
        call_start();
        call_reserve = FS_EXT4_RESERVE_JOIN;
        err = call_end(ext4_ftruncate(f, step), true);
        if (err != FS_OK)
            return err;
    }
}

// The same of the file `path_a` names, on its way to nothing.
static fs_err_t cut_path_steps(void) {
    ext4_file f;
    call_start();
    fs_err_t err = call_end(ext4_fopen2(&f, path_a, O_RDWR), true);
    if (err != FS_OK)
        return err;
    err = cut_steps(&f, 0);
    ext4_fclose(&f);
    return err;
}

// A long file's first step, on a card too full to move it: the space it frees is there when
// this returns.
static fs_err_t cut_step(uint32_t ino) {
    bool last;
    return one_step(ino, &last);
}

// The removal directory's first entry, `ino` at `path_a`: its next step, or its removal.
static fs_err_t rm_step(uint32_t ino, bool is_dir) {
    fs_err_t err;
    if (is_dir) {
        uint64_t mapped = 0, size = 0, step = 0;
        uint32_t links = 0;
        bool fixed = false, more = false;
        call_start();
        err = call_end(inode_reach(ino, 0, &mapped, &size, &links, &fixed, &step), true);
        if (err != FS_OK)
            return err;
        call_start();
        if (size <= 2 * (uint64_t)block_size) { // what ext4_dir_cut() leaves
            rm_empty = 0;
            call_hold = FS_EXT4_HOLD_NAME;      // its extent tree goes too
            return call_end(ext4_dir_rm(path_a), true);
        }
        call_reserve = FS_EXT4_RESERVE_JOIN;
        return call_end(ext4_dir_cut(MP, ino, &more), true);
    }
    bool last;
    err = one_step(ino, &last);
    if (err != FS_OK || !last)
        return err;
    call_start();
    call_hold = FS_EXT4_HOLD_NAME;
    return call_end(ext4_fremove(path_a), true);
}

static fs_err_t e_background(bool *more) {
    *more = false;
    // A group past its age is committed, whatever the mode is now. Its failure makes the card
    // read-only, and nobody is waiting for the result: the card's code logs it (decision 45).
    if (mounted && !ro && fs_ext4_group_wait_ms() == 0) {
        fs_err_t err = commit_now(false);
        if (err != FS_OK)
            return err;
    }
    cache_size_for_group();
    if (mounted && dev.bd->bc->ref_blocks > dev.bd->bc->cnt)
        ext4_cache_trim(MP, false);             // the group is committed, or the heap got short
    if (!mounted || ro || !rm_pending)
        return FS_OK;
    *more = true;
    if (rm_wait) {
        rm_wait--;
        return FS_OK;
    }
    uint32_t ino = 0;
    bool is_dir = false;
    fs_err_t err = rm_first(&ino, &is_dir);
    if (err == FS_OK && !ino) {
        rm_pending = false;
        *more = false;
        return FS_OK;
    }
    if (err == FS_OK)
        err = rm_step(ino, is_dir);
    // A step fails only for memory, the card (failed, or gone), or a full card's room; any other
    // answer is an entry no step will remove (a name typed as a file on a directory, ...): damage,
    // found in a call that writes (decision 34), and the queue would stop at it for good.
    if (err != FS_OK && err != FS_NOMEM && err != FS_IO && err != FS_NOSPC && err != FS_NOCARD &&
        err != FS_ROFS && !ro) {
        go_read_only(FS_EXT4_RO_DAMAGE);
        err = FS_CORRUPT;
    }
    if (ro) {
        *more = false;                          // nothing more until the next mount
    } else if (err == FS_OK) {
        rm_refused = 0;
    } else {
        // Refused at its start (the budget, decision 33), or the card failed a read: later, at
        // twice the wait each time, up to 64 calls.
        rm_refused++;
        rm_wait = 1u << (rm_refused < 6 ? rm_refused : 6);
    }
    return err;
}

uint32_t fs_ext4_removal_refused(void) {
    return rm_refused;
}

static fs_err_t e_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime) {
    at_t at;
    struct ext4_time t;
    fs_err_t err = walk(who, path, path_a, &at, true);
    if (err != FS_OK)
        return err;
    if (!at.ino)
        return FS_NOENT;
    if (!time_held(mtime, &t))
        return FS_INVAL;
    if (ro)
        return FS_ROFS;
    return stamp(at.ino, t);
}

static fs_err_t e_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, true);
    if (err != FS_OK)
        return err;
    if (!at.ino)
        return FS_NOENT;
    if (ro)
        return FS_ROFS;
    // Joins the group, as stamp() does (#1457): a transaction of its own cost about 140 ms, and
    // SFTP's upload (private, then widened) paid it on every file. It changes one inode and
    // allocates nothing, so GROUP_PLAIN. A power cut loses the change with the group: with the
    // create it was grouped with, the file goes too, private as it began; a mode set on an
    // older file is lost alone, and the file keeps its old mode (a chmod that narrows one is
    // the same risk as any group's, bounded by its age; sync, fsync or close ends it sooner).
    bool file = at.type == EXT4_DE_REG_FILE;
    if (file)
        from_parent(path_a, &at);               // the host tests' check
    call_start();
    call_keeps_names = dirs_apart(at.ino, at.type);
    group_join(GROUP_PLAIN, FS_EXT4_RESERVE_INODE);
    int r = ext4_mode_set_inode(path_a, file ? at.ino : 0, mode & 07777);
    return call_end(group_joined(r, 0), true);
}

static fs_err_t e_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, true);
    if (err != FS_OK)
        return err;
    if (!at.ino)
        return FS_NOENT;
    if (ro)
        return FS_ROFS;
    bool file = at.type == EXT4_DE_REG_FILE;
    if (file)
        from_parent(path_a, &at);
    call_start();                               // joins like e_set_mode() (#1457)
    call_keeps_names = dirs_apart(at.ino, at.type);
    group_join(GROUP_PLAIN, FS_EXT4_RESERVE_INODE);
    int r = ext4_owner_set_inode(path_a, file ? at.ino : 0, uid, gid);
    return call_end(group_joined(r, 0), true);
}

static fs_err_t e_space(uint64_t *total, uint64_t *free_bytes) {
    if (!mounted)
        return FS_NOCARD;
    struct ext4_mount_stats st;
    call_start();
    fs_err_t err = call_end(ext4_mount_point_stats(MP, &st), false);
    if (err != FS_OK)
        return err;
    *total = st.blocks_count * st.block_size;
    *free_bytes = st.free_blocks_count * st.block_size;
    return FS_OK;
}

static fs_err_t e_room(fs_room_t *r) {
    if (!mounted)
        return FS_NOCARD;
    struct ext4_mount_stats st;
    call_start();
    fs_err_t err = call_end(ext4_mount_point_stats(MP, &st), false);
    if (err != FS_OK)
        return err;
    *r = (fs_room_t){ .total = st.blocks_count * st.block_size,
                      .free_bytes = st.free_blocks_count * st.block_size,
                      .inodes = st.inodes_count, .free_inodes = st.free_inodes_count };
    return FS_OK;
}

static fs_card_t e_card_id(void) {
    return card_gen;
}

static bool e_read_only(void) {
    return ro != 0;
}

static fs_err_t e_key_of(const fs_cred_t *who, const char *path, unsigned want, fs_key_t *key) {
    at_t at;
    fs_err_t err = walk(who, path, path_a, &at, false);
    if (err != FS_OK)
        return err;
    if (!at.ino)
        return FS_NOENT;
    err = want_access(who, &at, want);
    if (err != FS_OK)
        return err;
    uint32_t gen = 0;
    call_start();
    err = call_end(inode_info(at.ino, &gen, NULL, NULL), false);
    if (err == FS_OK)
        *key = (fs_key_t){ at.ino, gen };
    return err;
}

// --- the volume (fs_vol.h) ------------------------------------------------------------------

// lwext4's error number in words, for "mount failed: %s (%d)".
static const char *errno_words(int r) {
    switch (r) {
    case EIO:     return "the card failed a read or write";
    case ENOMEM:  return "not enough memory";
    case ENOTSUP: return "a feature lwext4 doesn't support";
    case EINVAL:  return "the volume is damaged";
    case ENOSPC:  return "the card is too small";
    case ENODEV:
    case ENXIO:   return "card not ready";
    }
    return "the file system failed";
}

static void why_set(fs_why_t *why, const char *words, int code) {
    if (why)
        *why = (fs_why_t){ words, code };
}

// Lets the mount go. Writing nothing when read-only, or when the journal's stop fails (#1266:
// ext4_umount() drops by itself when the device refuses writes).
static void let_go(void) {
    dirs_forget();
    if (mounted) {
        bool drop = ro || dev.bd->write_error;
        if (!drop && group_is_open()) {         // an unmount commits the group
            call_start();
            call_end(group_commit(), true);
            drop = ro || dev.bd->write_error;
        }
        if (!drop && ext4_journal_stop(MP) != EOK)
            drop = true;
        if (drop || dev.bd->write_error)
            ext4_umount_drop(MP);
        else
            ext4_umount(MP);
        mounted = false;
    }
    if (registered) {
        ext4_device_unregister(DEV);
        registered = false;
    }
    ext4_trans_start_hook = NULL;
    ext4_trans_group_hook = NULL;
    ext4_write_room_hook = NULL;
    ext4_mem_reclaim = NULL;
    ext4_mem_records_end();
}

static char refusal_words[96];

static bool shape_read(void *ctx, uint64_t off, void *buf, size_t len) {
    (void)ctx;
    return dev.read(dev.read_ctx, off, buf, len);
}

// The slots of the cache's records: one for each block of its threshold, but no more than the
// budget has room for blocks (a test build's `mem limit` can set a threshold far past that).
static unsigned record_slots(void) {
    ext4_mem_stats_t s;
    ext4_mem_stats(&s);
    size_t most = s.budget / dev.params->block_size, want = CONFIG_BLOCK_DEV_CACHE_SIZE;
    return (unsigned)(s.budget && most < want ? most : want);
}

static fs_mount_t e_mount(fs_why_t *why, const char **kind, const char **refusal) {
    let_go();
    if (!dev.bd) {
        why_set(why, fs_ext4_backend.no_card.words, fs_ext4_backend.no_card.code);
        return FS_MOUNT_FAILED;
    }
    ext4_shape_want_t want = ext4_format_want(dev.params, dev.bytes);
    ext4_shape_t shape = ext4_shape_check(&want, shape_read, NULL, refusal_words,
                                          sizeof refusal_words);
    if (shape == EXT4_SHAPE_IO) {
        why_set(why, errno_words(EIO), EIO);
        return FS_MOUNT_FAILED;
    }
    if (shape == EXT4_SHAPE_NOT_EXT4) {
        why_set(why, "There is no valid ext4 volume", (int)shape);
        return FS_MOUNT_FAILED;
    }
    if (shape != EXT4_SHAPE_OK) {
        *refusal = refusal_words;
        return FS_MOUNT_REFUSED;
    }
    // The superblock's error flag (s_state 0x2), which lwext4 keeps as it finds it
    // (lib/lwext4/SOS-CHANGES.md); whether the journal is replayed is known after recovery.
    uint8_t state[2];
    if (!shape_read(NULL, 1024 + 0x3A, state, sizeof state)) {
        why_set(why, errno_words(EIO), EIO);
        return FS_MOUNT_FAILED;
    }
    mount_info = (fs_ext4_mount_info_t){ .error_flag = (state[0] & 0x02) != 0 };
    dev.bd->write_error = 0;
    const uint32_t failures = dev_failures;
    const char *damaged = "the volume is damaged";
    int r = ext4_device_register(dev.bd, DEV);
    if (r != EOK) {
        why_set(why, errno_words(r), r);
        return FS_MOUNT_FAILED;
    }
    registered = true;
    ext4_time_hook = time_hook;
    ext4_trans_start_hook = trans_hook;
    ext4_trans_group_hook = group_hook;
    ext4_write_room_hook = write_room_hook;
    ext4_mem_reclaim = reclaim_cache;
    ext4_mem_records(sizeof(struct ext4_buf), record_slots());
    r = ext4_mount(DEV, MP, false);
    if (r == EOK) {
        mounted = true;
        damaged = "the journal or the volume is damaged";  // recovery reads every group too
        r = ext4_recover(MP);
        mount_info.recovered = r == EOK && jbd_recover_replayed;   // a log was there, replayed
        // A replay writes any block of the volume, so what the shape check looked at is looked
        // at again before the journal is used and files are.
        if (mount_info.recovered)
            shape = ext4_shape_check(&want, shape_read, NULL, refusal_words, sizeof refusal_words);
        if (shape == EXT4_SHAPE_IO)
            r = EIO;
        if (r == EOK && shape == EXT4_SHAPE_OK)
            r = ext4_journal_start(MP);
    }
    if (r != EOK || shape != EXT4_SHAPE_OK) {
        ro = FS_EXT4_RO_WRITE_ERROR;            // nothing more written: the drop below
        let_go();
        ro = FS_EXT4_WRITABLE;
        if (r == EOK) {
            *refusal = refusal_words;
            return FS_MOUNT_REFUSED;
        }
        // An EIO of lwext4's own, with every read and write done: what it read is wrong. The code
        // stays EIO, for which the card is started afresh at the next try (files/sdcard.c).
        bool answered = r == EIO && shape != EXT4_SHAPE_IO && dev_failures == failures;
        why_set(why, answered ? damaged : errno_words(r), r);
        return FS_MOUNT_FAILED;
    }
    struct ext4_mount_stats st;
    block_size = ext4_mount_point_stats(MP, &st) == EOK ? st.block_size : 4096;
    ext4_mem_big = block_size;
    ro = FS_EXT4_WRITABLE;
    drained = false;
    group_stats = (fs_ext4_group_stats_t){ 0 };
    group_bytes = 0;
    group_changes = 0;
    group_freed = false;
    group_held = false;
    group_late = false;
    rm_pending = true;                          // the first fs_background() looks
    rm_empty = 0;
    rm_refused = rm_wait = 0;
    if (++card_gen == 0)
        card_gen = 1;
    *kind = "ext4";
    return FS_MOUNTED;
}

static void e_unmount(void) {
    let_go();
}

static fs_err_t e_format(void *work, size_t work_len, fs_why_t *why) {
    (void)work;
    (void)work_len;
    let_go();
    if (!dev.bd) {
        why_set(why, fs_ext4_backend.no_card.words, fs_ext4_backend.no_card.code);
        return FS_NOCARD;
    }
    ext4_time_hook = time_hook;                 // the volume's and the new inodes' times
    uint8_t uuid[16];
    uint32_t seed[4];
    if (dev.random) {
        dev.random(uuid, sizeof uuid);
        dev.random(seed, sizeof seed);
    } else {
        for (unsigned i = 0; i < sizeof uuid; i++)
            uuid[i] = (uint8_t)(0x50 + i);
    }
    dev.bd->write_error = 0;
    int r = ext4_format(dev.bd, dev.params, uuid, dev.random ? seed : NULL);
    if (r != EOK) {
        why_set(why, errno_words(r), r);
        return r == ENOMEM ? FS_NOMEM : FS_IO;
    }
    return FS_OK;
}

static fs_err_t e_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    if (!mounted) {
        why_set(why, fs_ext4_backend.no_card.words, fs_ext4_backend.no_card.code);
        return FS_NOCARD;
    }
    struct ext4_mount_stats st;
    int r = ext4_mount_point_stats(MP, &st);
    if (r != EOK) {
        why_set(why, errno_words(r), r);
        return FS_IO;
    }
    strcpy(v->kind, "ext4");
    v->total = st.blocks_count * st.block_size;
    v->unit = st.block_size;
    v->free_bytes = flags & FS_VOLUME_FREE ? st.free_blocks_count * st.block_size : 0;
    return FS_OK;
}

static void e_card_event(fs_card_event_t e) {
    (void)e;
}

const fs_backend_t fs_ext4_backend = {
    .kind = "ext4",
    .format_work = 0,                   // lwext4's own allocator holds what the format needs
    .no_card = { "card not ready", ENODEV },
    .mount = e_mount,
    .unmount = e_unmount,
    .format = e_format,
    .volume = e_volume,
    .card_event = e_card_event,
    .heap_growth = ext4_mem_sram_growth,
    .open = e_open,
    .read = e_read,
    .write = e_write,
    .seek = e_seek,
    .tell = e_tell,
    .size = e_size,
    .file_id = e_file_id,
    .fstat = e_fstat,
    .truncate = e_truncate,
    .sync = e_sync,
    .sync_all = e_sync_all,
    .close = e_close,
    .set_open = e_set_open,
    .stat = e_stat,
    .opendir = e_opendir,
    .readdir = e_readdir,
    .dir_size = e_dir_size,
    .dir_id = e_dir_id,
    .dir_tell = e_dir_tell,
    .dir_seek = e_dir_seek,
    .closedir = e_closedir,
    .mkdir = e_mkdir,
    .remove = e_remove,
    .rename = e_rename,
    .replace = e_replace,
    .background = e_background,
    .call_done = e_call_done,
    .set_times = e_set_times,
    .time_ok = time_ok,
    .set_mode = e_set_mode,
    .set_owner = e_set_owner,
    .space = e_space, .room = e_room,
    .card_id = e_card_id,
    .key_of = e_key_of,
    .read_only = e_read_only,
};
