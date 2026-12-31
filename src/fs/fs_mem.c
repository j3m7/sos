// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's backend in memory (fs_mem.h): an ext4 card as SOS's ext4 backend (fs_ext4.c)
// shows it, for host tests. tests/test_fs_diff.c holds it to that backend, call by call, over
// random sequences on a real ext4 image: a rule changed here without the backend's changing
// fails there, for the calls and names that test draws (its header says which it doesn't). The
// rules:
//   - Paths are absolute; '/' separates, and empty components are skipped. "." stays and
//     ".." goes up (the root's is the root). A path that ends in one of them, or "/", names a
//     directory itself: fs_stat() gives it, unnamed, and the attribute calls change it; open,
//     remove and rename refuse it (FS_INVAL), and mkdir says FS_EXIST. A separator after the
//     last name asks for a directory: on a file FS_NOTDIR, on a directory the directory itself,
//     and on a missing name only mkdir and a directory's rename may make it (an open with
//     FS_O_CREATE is FS_ISDIR, a file's rename FS_NOTDIR).
//   - A name is its bytes: case counts, and dots and spaces at its end are part of it; up to 255
//     bytes, and the whole path as the ext4 backend writes it under FS_MEM_PATH_MAX, else
//     FS_NAMETOOLONG. (The characters no card name may have are the layer's to refuse: fs.c's
//     path_ok().) '\' is a name's byte like any other.
//   - A missing directory on the way: FS_NOPATH; a file on the way: FS_NOTDIR. fs_opendir() of a
//     missing name is FS_NOPATH, of a file FS_NOTDIR.
//   - "/.removing", the ext4 backend's own directory, and every path into it: FS_ACCES. It is
//     not listed, and nothing is ever in it here.
//   - Opening a directory: FS_ISDIR. CREATE|EXCL on a name that is there: FS_EXIST.
//   - Removing a non-empty directory: FS_NOTEMPTY. One open as a directory handle is removed or
//     renamed all the same: removed, the handle reads nothing more (FS_STALE); renamed, it
//     reads on.
//   - Renaming onto another existing name: FS_EXIST, and onto the same entry: done. With
//     FS_RENAME_REPLACE a file takes a file's place; onto a directory FS_ISDIR, a directory onto
//     a file FS_NOTDIR, a directory onto a directory FS_EXIST still. A directory into itself or
//     under itself: FS_INVAL. The first replace that displaces a file stamps the root: the ext4
//     backend makes /.removing then.
//   - A file's size is the file's: every handle, fs_stat() and a listing see what is there now,
//     whoever wrote it. A seek past the end of a file open to write extends it with zeros; open
//     to read, it stops at the end.
//   - A directory's size, from fs_dir_size(), fs_stat() and a listing: two 4096-byte blocks,
//     the root's too, while its entries fit a block.
//   - Times: from 1970 to 2038 (0 to 0x7FFFFFFF seconds), with nanoseconds. A file is stamped from the clock
//     (fs_mem_set_clock()) when it is made, and at fs_sync() and at its close if a handle open to
//     write made, emptied, wrote or cut it; a directory when it is made and whenever an entry is made in it,
//     removed from it, or renamed into or out of it (§4.4). fs_set_times() outside the range is
//     FS_INVAL; fs_close_at() with such a time closes as fs_close() does.
//   - Identity (decision 23): a number and a generation from the moment an entry is made, the
//     same from open, stat, a listing and the key lookup; the root's is (2, 0). A later entry
//     may take a removed one's number, never its generation.
//   - A new file or directory has fs_made_owner()'s owner and mode for the credential that made
//     it (0644 or 0755, private 0600 or 0700); the root 0777 and uid and gid 0, and so is what
//     fs_mem_put() makes. fs_set_mode() and fs_set_owner() change them, on a directory named by
//     itself too.
//   - The card id moves on at fs_mem_reset() and fs_mem_card_change(); a card change forgets
//     open directories and files. A format starts from an empty root with the clock's time
//     and mode 0777; another card (fs_mem_card_change(false)) from one with time 0, as the
//     twin's, whose image was made before any test set its clock.
//
// What an ext4 card does and this doesn't (the differential test leaves each out, and a test
// that needs one runs on the ext4 RAM disk: a twin, tests/fs_mem_ext4.c):
//   - lost+found in the root: a card here starts empty.
//   - Listings in hash order: here in the order of the slots, and a new entry takes the lowest
//     free one: the order entries were made in, while none is removed. Tests compare listings
//     as sets, or say which order they lean on.
//   - Space in blocks, and the room a journal, the inodes and a directory's blocks take: the
//     capacity here holds the files' bytes and nothing else; a write that doesn't fit writes
//     what fits and says FS_NOSPC.
//   - What the ext4 backend does with a file past its step of 1 MB: the removal in the
//     background, the new identity an emptied one gets (#1297), fs_truncate()'s FS_INVAL for a
//     long cut, and the root's time moving when the first such removal or emptying makes
//     /.removing. Here a long file is as any other, and only the first replace stamps the root.
//   - The value of an identity: a number and a generation here too, not the card's.
//   - Read-only after an error (decision 32), and the memory budget (decision 33).
//   - The size of a directory whose entries outgrew a block: a card's index takes blocks of
//     its own and a directory keeps the blocks it grew to; here it is a block more for each
//     block of entries, and shrinks.
//   - Links and special files (FS_KIND_LINK, FS_INVAL to open): SOS makes none, and none can
//     be here.
//   - The volume calls as ext4 has them: a format here asks for FS_MEM_FORMAT_WORK bytes of
//     work memory (FS_NOMEM with less), which the layer's tests of that path need, where the
//     ext4 backend asks for none; and the words and code for no card are this backend's own.

#include "fs/fs_mem.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROOT (-1)
#define NONE (-2)
#define NAME_MAX_BYTES 255              // ext4's: bytes, whatever they spell
#define BLOCK 4096u                     // a directory's size is whole blocks
#define ROOT_INO 2u                     // ext4's root inode
#define FIRST_INO 12u                   // ... and the first one a file gets
#define TIME_MAX 0x7FFFFFFF             // 2038-01-19: ext4's 32-bit times as fs_ext4.c holds them
#define RM_NAME ".removing"             // the ext4 backend's own directory in the root

typedef struct {
    bool used, dir;
    int parent;                         // ROOT or an index
    uint32_t serial;                    // this entry's life: its generation, and a handle's
                                        //   check that the entry is still its own
    fs_time_t mtime;
    uint16_t mode, uid, gid;
    uint8_t *data;
    size_t size;
    uint64_t size_said;                 // fs_mem_set_size()'s, while not 0
    unsigned opens;                     // directory handles open on it
    char name[NAME_MAX_BYTES + 1];
} node_t;

typedef struct {
    int node;
    uint32_t serial;
    uint64_t pos;
    unsigned flags;
    bool written;                       // made, emptied, written or cut since the last stamp
    fs_card_t opened_on;                // the card it was opened on (fs_mem_open_files())
} mem_file_t;

typedef struct {
    int node;                           // ROOT or an index
    uint32_t serial;                    // 0 for the root
    uint64_t pos;                       // the next entry to look at
} mem_dir_t;

_Static_assert(sizeof(mem_file_t) <= sizeof(fs_file_store_t), "a file's state fits its handle");
_Static_assert(sizeof(mem_dir_t) <= sizeof(fs_dir_store_t), "a directory's state fits");
_Static_assert(_Alignof(mem_file_t) <= _Alignof(fs_file_store_t), "and is aligned");
_Static_assert(_Alignof(mem_dir_t) <= _Alignof(fs_dir_store_t), "and is aligned");

static node_t nodes[FS_MEM_ENTRIES];
static node_t root_node;                // the root's date, mode and owner
static node_t no_node;                  // what node_at(NONE) gives: unused, all zeros
static bool rm_dir_made;                // the card has its removal directory (rename_())
static unsigned root_opens;
static uint64_t capacity = FS_MEM_CAPACITY, used_bytes;
static fs_time_t clock_now;
static uint32_t serials;
static fs_card_t card = 1;              // never reset: a new card id at every reset too
static bool mounted = true;
static const char *refuse_kind;          // fs_mem_refuse()
static int last_event = -1;
static unsigned open_files;             // fs_mem_open_files()
static unsigned write_opens;            // fs_mem_write_opens()
static unsigned calls[FS_MEM_OPS];
static unsigned fail_at[FS_MEM_OPS];    // the call count that fails; 0: none
static bool fail_on[FS_MEM_OPS];        // ... and every one after it (fs_mem_fail_from())
static fs_err_t fail_err[FS_MEM_OPS];
static size_t read_max;                 // fs_mem_read_max(); 0: no limit
static fs_mem_watch_fn *watcher;        // fs_mem_watch()
static unsigned dirs_most;              // fs_mem_dirs_open()'s most

// Counts the call; true (with *err) when it is the one set to fail.
static bool hit(fs_mem_op_t op, fs_err_t *err) {
    calls[op]++;
    if (fail_at[op] && (calls[op] == fail_at[op] || (fail_on[op] && calls[op] > fail_at[op]))) {
        if (!fail_on[op])
            fail_at[op] = 0;
        *err = fail_err[op];
        return true;
    }
    return false;
}

#define CALL(op)                                                                            \
    do {                                                                                    \
        fs_err_t injected_;                                                                 \
        if (hit(op, &injected_))                                                            \
            return injected_;                                                               \
    } while (0)

static mem_file_t *file_of(fs_file_store_t *s) {
    return (mem_file_t *)(void *)s;
}

static const mem_file_t *cfile_of(const fs_file_store_t *s) {
    return (const mem_file_t *)(const void *)s;
}

static mem_dir_t *dir_of(fs_dir_store_t *s) {
    return (mem_dir_t *)(void *)s;
}

static const mem_dir_t *cdir_of(const fs_dir_store_t *s) {
    return (const mem_dir_t *)(const void *)s;
}

static int live(int node, uint32_t serial);

// An entry's identity, as the ext4 backend gives an inode's: a number that the next file made
// may take once this one is gone, and a generation that is new each time.
static fs_id_t id_of(int i) {
    if (i < 0 || i >= FS_MEM_ENTRIES)
        return (fs_id_t){ ROOT_INO, 0 };
    return (fs_id_t){ FIRST_INO + (uint32_t)i, nodes[i].serial };
}

// fs_mem_watch()'s call, for a handle whose file is still there.
static void watch(fs_mem_op_t op, const fs_file_store_t *s) {
    const mem_file_t *f = cfile_of(s);
    int i = watcher ? live(f->node, f->serial) : -1;
    if (i >= 0)
        watcher(op, id_of(i), nodes[i].size_said ? nodes[i].size_said : nodes[i].size);
}

// A time the card holds (fs_ext4.c's time_held()), and the clock as it stamps (its time_hook()).
static bool time_held(fs_time_t t) {
    return t.sec >= 0 && t.sec <= TIME_MAX && t.nsec <= 999999999;
}

static fs_time_t clock_stamp(void) {
    return clock_now.sec < 0          ? (fs_time_t){ 0 }
           : clock_now.sec > TIME_MAX ? (fs_time_t){ .sec = TIME_MAX }
                                      : clock_now;
}

// --- names and paths ------------------------------------------------------------------------

static bool is_sep(char c) {
    return c == '/';
}

// The index of names. find() is asked for every name of every path, and node_new() for a free
// entry: a scan of all FS_MEM_ENTRIES for each made a suite with a large card (tar's 16,500
// entries) spend nearly all its time here. So the entries in use hang in chains by a hash of
// their directory and name (idx_head[] and idx_next[] hold an entry's index + 1, 0 for none), and
// free_from is an index below which no entry is free. Nothing a caller can see changes: find()
// gives the lowest entry of that name in that directory and node_new() takes the lowest free
// entry, as the scans did, and a listing still goes by position in nodes[]. Whoever changes an
// entry's name or directory takes it out of the index first (idx_del()) and puts it back after
// (idx_add()). With FS_MEM_CHECK_INDEX defined (test_fs_diff's build), both ask the scans too,
// and a different answer stops the run.
#define IDX_BUCKETS (FS_MEM_ENTRIES < 64 ? 64 : FS_MEM_ENTRIES)
static int idx_head[IDX_BUCKETS], idx_next[FS_MEM_ENTRIES];
static int free_from;

static unsigned idx_hash(int dir, const char *name) {
    uint32_t h = 2166136261u ^ (uint32_t)dir;                   // FNV-1a
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = (h ^ *p) * 16777619u;
    return h % IDX_BUCKETS;
}

static void idx_add(int i) {
    if (i < 0 || i >= FS_MEM_ENTRIES)
        return;
    unsigned b = idx_hash(nodes[i].parent, nodes[i].name);
    idx_next[i] = idx_head[b];
    idx_head[b] = i + 1;
}

// A chain longer than the entries there are doesn't end: an entry was put in twice.
static void idx_step(int *steps) {
    if (++*steps > FS_MEM_ENTRIES) {
        fprintf(stderr, "fs_mem: the index of names is broken: a chain without an end\n");
        abort();
    }
}

static void idx_del(int i) {
    int steps = 0;
    if (i < 0 || i >= FS_MEM_ENTRIES)
        return;
    for (int *at = &idx_head[idx_hash(nodes[i].parent, nodes[i].name)]; *at; at = &idx_next[*at - 1]) {
        idx_step(&steps);
        if (*at == i + 1) {
            *at = idx_next[i];
            idx_next[i] = 0;
            return;
        }
    }
}

#ifdef FS_MEM_CHECK_INDEX
static void idx_differs(const char *what, int said, int scan) {
    fprintf(stderr, "fs_mem: %s: the index says %d, a scan %d\n", what, said, scan);
    abort();
}
#endif

static int find(int dir, const char *name) {
    int found = NONE, steps = 0;
    for (int at = idx_head[idx_hash(dir, name)]; at; at = idx_next[at - 1]) {
        int i = at - 1;
        idx_step(&steps);
        if (nodes[i].parent == dir && !strcmp(nodes[i].name, name) && (found == NONE || i < found))
            found = i;
    }
#ifdef FS_MEM_CHECK_INDEX
    int scan = NONE;
    for (int i = 0; i < FS_MEM_ENTRIES && scan == NONE; i++)
        if (nodes[i].used && nodes[i].parent == dir && !strcmp(nodes[i].name, name))
            scan = i;
    if (scan != found)
        idx_differs(name, found, scan);
#endif
    return found;
}

typedef struct {
    int dir;                            // the directory the last name is in
    int node;                           // the entry it names, NONE if missing
    bool origin;                        // a directory itself: node is that directory
    bool dir_only;                      // a missing name with a separator after it
    char name[NAME_MAX_BYTES + 1];      // the last name
} walk_t;

static bool is_dir(int i) {
    return i == ROOT || (i >= 0 && i < FS_MEM_ENTRIES && nodes[i].dir);
}

static node_t *node_at(int i) {
    if (i == ROOT)
        return &root_node;
    return i >= 0 && i < FS_MEM_ENTRIES ? &nodes[i] : &no_node;     // NONE: no node
}

// The length of a directory's path as the ext4 backend writes it ("/a/b"; the root's is 1).
static size_t canon_len(int i) {
    size_t n = 0;
    for (; i != ROOT; i = nodes[i].parent)
        n += 1 + strlen(nodes[i].name);
    return n ? n : 1;
}

// Whether `who` has `want` (FS_ACC_*) on node `i`: fs_access_ok() on its owner and mode. `who` NULL
// passes.
static bool has_access(const fs_cred_t *who, int i, unsigned want) {
    const node_t *nd = node_at(i);
    return fs_access_ok(who, nd->uid, nd->gid, nd->mode, is_dir(i), want);
}

// fs_ext4.c's walk(), check for check and in its order.
static fs_err_t walk(const fs_cred_t *who, const char *path, walk_t *w) {
    if (!mounted)
        return FS_NOCARD;               // every path call comes through here
    if (!path || !is_sep(*path))
        return FS_INVAL;
    *w = (walk_t){ .dir = ROOT, .node = ROOT, .origin = true };
    size_t o = 1;                       // the path so far, as the ext4 backend would write it
    for (const char *p = path;;) {
        while (is_sep(*p))
            p++;
        if (!*p)
            break;
        size_t n = strcspn(p, "/");
        if (w->node == NONE)
            return FS_NOPATH;           // a directory on the way is missing
        if (!is_dir(w->node))
            return FS_NOTDIR;           // a file on the way
        bool dot = n == 1 && p[0] == '.';
        bool dotdot = n == 2 && p[0] == '.' && p[1] == '.';
        if (dot || dotdot) {
            if (dotdot && w->node != ROOT) {
                w->node = nodes[w->node].parent;
                o = canon_len(w->node);
            }
            w->origin = true;
            p += n;
            continue;
        }
        if (n > NAME_MAX_BYTES)
            return FS_NAMETOOLONG;
        if (o + 1 + n >= FS_MEM_PATH_MAX)
            return FS_NAMETOOLONG;      // the whole path, where the ext4 backend's buffer ends
        o += (o > 1) + n;
        if (w->node == ROOT && n == sizeof RM_NAME - 1 && !memcmp(p, RM_NAME, n))
            return FS_ACCES;            // the removal directory is the ext4 backend's own
        // Every directory a name is looked up in must be one `who` may pass through (§4). ".",
        // ".." and the names before them were checked as they were passed.
        if (!has_access(who, w->node, FS_ACC_X))
            return FS_ACCES;
        memcpy(w->name, p, n);
        w->name[n] = 0;
        w->dir = w->node;
        w->node = find(w->dir, w->name);
        w->origin = false;
        p += n;
    }
    // A trailing separator after a name: the name must be a directory. One that is there is named
    // itself; a missing one can only be made a directory.
    size_t len = strlen(path);
    if (len > 1 && is_sep(path[len - 1]) && !w->origin) {
        if (w->node == NONE) {
            w->dir_only = true;
            return FS_OK;
        }
        w->origin = true;
    }
    if (w->origin && !is_dir(w->node))
        return FS_NOTDIR;
    return FS_OK;
}

// A directory's size, as lwext4 gives a small one: two blocks from the start, its index's root
// and one leaf, the root directory's too. Past a block of entries ("." and ".." 12 bytes each,
// an entry 8 and its name, in fours) a block more for each: near what a card takes, not its
// count (the header).
static uint64_t dir_bytes(int dir) {
    uint64_t n = 24;
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used && nodes[i].parent == dir)
            n += 8 + ((strlen(nodes[i].name) + 3) & ~(size_t)3);
    return ((n + BLOCK - 1) / BLOCK + 1) * BLOCK;
}

// An entry in directory `dir` changed (made, removed, renamed into or out of it): the directory
// takes the clock's time, as lwext4 stamps it (§4.4).
static void dir_changed(int dir) {
    node_at(dir)->mtime = clock_stamp();
}

// `owner`: NULL for uid and gid 0 and 0644 or 0755.
static int node_new(int parent, const char *name, bool dir, const fs_owner_t *owner) {
#ifdef FS_MEM_CHECK_INDEX
    for (int i = 0; i < free_from; i++)
        if (!nodes[i].used)
            idx_differs("a free entry", free_from, i);
#endif
    for (int i = free_from; i < FS_MEM_ENTRIES; i++) {
        if (nodes[i].used)
            continue;
        node_t *nd = &nodes[i];
        *nd = (node_t){ .used = true, .dir = dir, .parent = parent, .serial = ++serials,
                        .mtime = clock_stamp(),
                        .mode = owner ? owner->mode : dir ? FS_MODE_DIR : FS_MODE_FILE,
                        .uid = owner ? owner->uid : 0, .gid = owner ? owner->gid : 0 };
        strcpy(nd->name, name);
        idx_add(i);
        free_from = i + 1;
        dir_changed(parent);
        return i;
    }
    free_from = FS_MEM_ENTRIES;
    return NONE;
}

static void node_free(int i) {
    if (i < 0 || i >= FS_MEM_ENTRIES)
        return;
    used_bytes -= nodes[i].size;
    free(nodes[i].data);
    if (nodes[i].used)
        idx_del(i);
    nodes[i] = (node_t){ 0 };
    if (i < free_from)
        free_from = i;
}

// The file's contents become `size` bytes long (new bytes zero), or FS_NOSPC with nothing
// changed.
static fs_err_t resize(node_t *nd, size_t size) {
    if (size == 0) {                    // emptied: nothing to keep, and no realloc() of 0 bytes
        used_bytes -= nd->size;
        free(nd->data);
        nd->data = NULL;
        nd->size = 0;
        nd->size_said = 0;
        return FS_OK;
    }
    bool grows = size > nd->size;
    if (grows && size - nd->size > capacity - used_bytes)
        return FS_NOSPC;
    if (grows) {
        uint8_t *d = realloc(nd->data, size);
        if (!d)
            return FS_NOMEM;
        memset(d + nd->size, 0, size - nd->size);
        nd->data = d;
    }
    used_bytes = used_bytes - nd->size + size;
    nd->size = size;
    nd->size_said = 0;
    return FS_OK;
}

static void fill_stat(int i, fs_stat_t *st) {
    memset(st, 0, sizeof *st);
    const node_t *nd = node_at(i);
    bool dir = i == ROOT || nd->dir;
    st->kind = dir ? FS_KIND_DIR : FS_KIND_FILE;
    st->size = dir ? dir_bytes(i) : nd->size_said ? nd->size_said : nd->size;
    st->mtime = nd->mtime;
    st->id = id_of(i);
    st->mode = nd->mode;
    st->uid = nd->uid;
    st->gid = nd->gid;
    if (i != ROOT)
        strcpy(st->name, nd->name);
}

// The entry a handle was opened on, or NONE when it is gone.
static int live(int node, uint32_t serial) {
    if (node == ROOT && serial == 0)
        return ROOT;
    if (node >= 0 && node < FS_MEM_ENTRIES && nodes[node].used && nodes[node].serial == serial)
        return node;
    return NONE;
}

static fs_key_t key_for(int i) {
    fs_id_t id = id_of(i);
    return (fs_key_t){ id.ino, id.gen };
}

// --- the access test (permissions.md §3, §4), as the ext4 backend makes it ---------------------

// The entry `i` of directory `dir` taken out of it: write and execute on the directory, and the
// sticky rule for the entry.
static fs_err_t entry_taken(const fs_cred_t *who, int dir, int i) {
    if (!who)
        return FS_OK;
    if (!has_access(who, dir, FS_ACC_W | FS_ACC_X))
        return FS_ACCES;
    const node_t *d = node_at(dir);
    return fs_sticky_ok(who, d->uid, d->mode, node_at(i)->uid) ? FS_OK : FS_ACCES;
}

// What an open for `flags` needs of the file `i`; FS_NOEXEC where only the execute flag is missing.
static fs_err_t file_access(const fs_cred_t *who, int i, unsigned flags) {
    unsigned want = ((flags & FS_O_READ) ? FS_ACC_R : 0) |
                    ((flags & (FS_O_WRITE | FS_O_TRUNC | FS_O_APPEND)) ? FS_ACC_W : 0) |
                    ((flags & FS_O_EXEC) ? FS_ACC_X : 0);
    if (has_access(who, i, want))
        return FS_OK;
    return (flags & FS_O_EXEC) && has_access(who, i, want & ~FS_ACC_X) ? FS_NOEXEC : FS_ACCES;
}

// --- files ----------------------------------------------------------------------------------

static fs_err_t m_open(fs_file_store_t *s, const fs_cred_t *who, const char *path,
                       unsigned flags, fs_key_t *key) {
    if (flags & ~(FS_O_READ | FS_O_EXEC | FS_O_YIELD))
        write_opens++;
    CALL(FS_MEM_OPEN);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.origin)
        return FS_INVAL;
    bool written = false;
    if (w.node != NONE) {
        node_t *nd = &nodes[w.node];
        if (nd->dir)
            return FS_ISDIR;
        if (flags & FS_O_EXCL)
            return FS_EXIST;
        err = file_access(who, w.node, flags);      // before anything is emptied
        if (err != FS_OK)
            return err;
        if (flags & FS_O_TRUNC) {
            resize(nd, 0);
            written = true;
        }
    } else {
        if (!(flags & FS_O_CREATE))
            return FS_NOENT;
        if (w.dir_only)
            return FS_ISDIR;            // a file can't be made with a '/' after it
        if (!has_access(who, w.dir, FS_ACC_W | FS_ACC_X))
            return FS_ACCES;
        fs_owner_t owner = fs_made_owner(who, false, flags);
        w.node = node_new(w.dir, w.name, false, &owner);
        if (w.node == NONE)
            return FS_NOSPC;
        written = flags & FS_O_WRITE;   // made by a handle that only reads: dated by node_new()
    }
    mem_file_t *f = file_of(s);
    *f = (mem_file_t){ .node = w.node, .serial = nodes[w.node].serial, .flags = flags,
                       .written = written, .opened_on = card };
    open_files++;
    if (flags & FS_O_APPEND)
        f->pos = nodes[w.node].size;    // once, here: not at each write
    *key = key_for(w.node);
    return FS_OK;
}

static fs_err_t m_read(fs_file_store_t *s, void *buf, size_t n, size_t *got) {
    watch(FS_MEM_READ, s);
    CALL(FS_MEM_READ);
    if (read_max && n > read_max)
        n = read_max;
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    node_t *nd = &nodes[i];
    size_t left = f->pos < nd->size ? (size_t)(nd->size - f->pos) : 0;
    *got = n < left ? n : left;
    if (*got)
        memcpy(buf, nd->data + f->pos, *got);
    f->pos += *got;
    return FS_OK;
}

static fs_err_t m_write(fs_file_store_t *s, const void *buf, size_t n, size_t *put) {
    watch(FS_MEM_WRITE, s);
    CALL(FS_MEM_WRITE);
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    node_t *nd = &nodes[i];
    size_t end = (size_t)f->pos + n;
    fs_err_t err = FS_OK;
    if (end > nd->size && end - nd->size > capacity - used_bytes) {
        end = nd->size + (size_t)(capacity - used_bytes);
        err = FS_NOSPC;
    }
    size_t fit = end > f->pos ? end - (size_t)f->pos : 0;
    if (end > nd->size) {
        fs_err_t grown = resize(nd, end);
        if (grown != FS_OK)
            return grown;
    }
    if (fit)
        memcpy(nd->data + f->pos, buf, fit);
    f->pos += fit;
    *put = fit;
    if (fit)
        f->written = true;
    return err;
}

static fs_err_t m_seek(fs_file_store_t *s, uint64_t pos) {
    watch(FS_MEM_SEEK, s);
    CALL(FS_MEM_SEEK);
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    node_t *nd = &nodes[i];
    if (pos > nd->size) {
        if (!(f->flags & FS_O_WRITE)) {
            pos = nd->size;             // open to read: it stops at the end
        } else {
            if (pos > SIZE_MAX)
                return FS_NOSPC;
            fs_err_t err = resize(nd, (size_t)pos);
            if (err != FS_OK)
                return err;
            f->written = true;
        }
    }
    f->pos = pos;
    return FS_OK;
}

static uint64_t m_tell(const fs_file_store_t *s) {
    calls[FS_MEM_TELL]++;
    return cfile_of(s)->pos;
}

// The file's size now, whoever wrote it: the inode's, as fs_ext4.c's size_now() reads it.
static uint64_t m_size(const fs_file_store_t *s) {
    calls[FS_MEM_SIZE]++;
    const mem_file_t *f = cfile_of(s);
    int i = live(f->node, f->serial);
    return i < 0 ? 0 : nodes[i].size;
}

static fs_err_t m_file_id(const fs_file_store_t *s, fs_id_t *id) {
    CALL(FS_MEM_FILE_ID);
    const mem_file_t *f = cfile_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    *id = id_of(i);
    return FS_OK;
}

static fs_err_t m_fstat(const fs_file_store_t *s, fs_stat_t *st) {
    CALL(FS_MEM_FSTAT);
    const mem_file_t *f = cfile_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    fill_stat(i, st);
    st->name[0] = 0;
    return FS_OK;
}

static fs_err_t m_truncate(fs_file_store_t *s) {
    watch(FS_MEM_TRUNCATE, s);
    CALL(FS_MEM_TRUNCATE);
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    if (f->pos < nodes[i].size) {       // nothing cut: no change to stamp
        resize(&nodes[i], (size_t)f->pos);
        f->written = true;
    }
    return FS_OK;
}

// A handle that made, emptied, wrote or cut its file stamps it with the clock, at a sync and at
// its close.
static void stamp(mem_file_t *f, int i) {
    if (f->written)
        nodes[i].mtime = clock_stamp();
    f->written = false;
}

static fs_err_t m_sync(fs_file_store_t *s) {
    watch(FS_MEM_SYNC, s);
    CALL(FS_MEM_SYNC);
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    stamp(f, i);
    return FS_OK;
}

// A close set to fail fails after it has let go of the file, and gives it no mode.
static fs_err_t m_close(fs_file_store_t *s, const fs_time_t *mtime, unsigned mode) {
    fs_err_t result = FS_OK;
    watch(FS_MEM_CLOSE, s);
    hit(FS_MEM_CLOSE, &result);
    mem_file_t *f = file_of(s);
    if (f->opened_on == card && open_files)
        open_files--;
    f->opened_on = 0;
    int i = live(f->node, f->serial);
    if (i < 0)
        return result;                  // a revoked reader's file, removed since: nothing to do
    if (mtime && time_held(*mtime))
        nodes[i].mtime = *mtime;
    else
        stamp(f, i);                    // a date the card can't hold: a plain close
    if (mode != FS_CLOSE_KEEPS_MODE && result == FS_OK)
        nodes[i].mode = (uint16_t)(mode & 07777);
    f->node = NONE;
    return result;
}

static fs_err_t m_set_open(fs_file_store_t *s, const fs_time_t *mtime, unsigned mode) {
    CALL(FS_MEM_SET_MODE);
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    if (mtime && !time_held(*mtime))
        return FS_INVAL;
    if (mtime) {
        nodes[i].mtime = *mtime;
        f->written = false;
    }
    if (mode != FS_CLOSE_KEEPS_MODE)
        nodes[i].mode = (uint16_t)(mode & 07777);
    return FS_OK;
}

// --- names and directories ------------------------------------------------------------------

static fs_err_t m_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    CALL(FS_MEM_STAT);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOENT;
    fill_stat(w.node, st);
    if (w.origin)
        st->name[0] = 0;
    return FS_OK;
}

static fs_err_t m_opendir(fs_dir_store_t *s, const fs_cred_t *who, const char *path) {
    CALL(FS_MEM_OPENDIR);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOPATH;               // "no such directory"
    if (!is_dir(w.node))
        return FS_NOTDIR;
    if (!has_access(who, w.node, FS_ACC_R | FS_ACC_X))
        return FS_ACCES;                // a listing gives sizes and dates: read and execute
    mem_dir_t *d = dir_of(s);
    *d = (mem_dir_t){ .node = w.node, .serial = w.node == ROOT ? 0 : nodes[w.node].serial };
    if (w.node == ROOT)
        root_opens++;
    else
        nodes[w.node].opens++;
    unsigned now_open = fs_mem_dirs_open(NULL);
    if (now_open > dirs_most)
        dirs_most = now_open;
    return FS_OK;
}

static fs_err_t m_readdir(fs_dir_store_t *s, fs_stat_t *st, bool names) {
    CALL(FS_MEM_READDIR);
    mem_dir_t *d = dir_of(s);
    if (live(d->node, d->serial) == NONE)
        return FS_STALE;
    st->name[0] = 0;
    for (; d->pos < FS_MEM_ENTRIES; d->pos++) {
        const node_t *nd = &nodes[d->pos];
        if (nd->used && nd->parent == d->node) {
            fill_stat((int)d->pos++, st);
            if (names) {                // nothing else, so that a caller who uses it is caught
                uint8_t kind = st->kind;
                memset(st, 0, offsetof(fs_stat_t, name));
                st->kind = kind;
            }
            break;
        }
    }
    return FS_OK;
}

static uint64_t m_dir_size(const fs_dir_store_t *s) {
    calls[FS_MEM_DIR_SIZE]++;
    const mem_dir_t *d = cdir_of(s);
    return live(d->node, d->serial) == NONE ? 0 : dir_bytes(d->node);
}

static fs_err_t m_dir_id(const fs_dir_store_t *s, fs_id_t *id) {
    CALL(FS_MEM_DIR_ID);
    const mem_dir_t *d = cdir_of(s);
    int i = live(d->node, d->serial);
    if (i == NONE)
        return FS_STALE;
    *id = id_of(i);
    return FS_OK;
}

static uint64_t m_dir_tell(const fs_dir_store_t *s) {
    calls[FS_MEM_DIR_TELL]++;
    return cdir_of(s)->pos;
}

static fs_err_t m_dir_seek(fs_dir_store_t *s, uint64_t pos) {
    CALL(FS_MEM_DIR_SEEK);
    mem_dir_t *d = dir_of(s);
    if (live(d->node, d->serial) == NONE)
        return FS_STALE;
    d->pos = pos < FS_MEM_ENTRIES ? pos : FS_MEM_ENTRIES;
    return FS_OK;
}

static fs_err_t m_closedir(fs_dir_store_t *s) {
    CALL(FS_MEM_CLOSEDIR);
    mem_dir_t *d = dir_of(s);
    int i = live(d->node, d->serial);
    if (i == ROOT && root_opens)
        root_opens--;
    else if (i >= 0 && nodes[i].opens)
        nodes[i].opens--;
    d->node = NONE;
    return FS_OK;
}

static fs_err_t m_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    CALL(FS_MEM_MKDIR);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node != NONE)
        return FS_EXIST;                // a directory named by itself too
    if (!has_access(who, w.dir, FS_ACC_W | FS_ACC_X))
        return FS_ACCES;
    fs_owner_t owner = fs_made_owner(who, true, flags);
    if (node_new(w.dir, w.name, true, &owner) == NONE)
        return FS_NOSPC;
    return FS_OK;
}

static bool has_entries(int dir) {
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used && nodes[i].parent == dir)
            return true;
    return false;
}

// The entry a path names, for the hooks: not a directory itself.
static fs_err_t named(const fs_cred_t *who, const char *path, walk_t *w) {
    fs_err_t err = walk(who, path, w);
    if (err != FS_OK)
        return err;
    if (w->origin)
        return FS_INVAL;
    return w->node == NONE ? FS_NOENT : FS_OK;
}

static fs_err_t m_remove(const fs_cred_t *who, const char *path) {
    CALL(FS_MEM_REMOVE);
    walk_t w;
    fs_err_t err = named(who, path, &w);
    if (err != FS_OK)
        return err;
    err = entry_taken(who, w.dir, w.node);
    if (err != FS_OK)
        return err;
    node_t *nd = node_at(w.node);
    if (nd->dir && has_entries(w.node))
        return FS_NOTEMPTY;
    node_free(w.node);
    dir_changed(w.dir);
    return FS_OK;
}

// Whether directory `inner` is `outer` or under it.
static bool under(int inner, int outer) {
    for (int i = inner; i >= 0 && i < FS_MEM_ENTRIES; i = nodes[i].parent)
        if (i == outer)
            return true;
    return false;
}

// fs_ext4.c's rename_(), check for check and in its order.
static fs_err_t rename_(const fs_cred_t *who, const char *from, const char *to, bool replace) {
    walk_t wf, wt;
    fs_err_t err = walk(who, from, &wf);
    if (err != FS_OK)
        return err;
    if (wf.origin)
        return FS_INVAL;
    if (wf.node == NONE)
        return FS_NOENT;
    node_t *nd = node_at(wf.node);
    err = walk(who, to, &wt);
    if (err != FS_OK)
        return err;
    if (wt.origin)
        return wt.node == wf.node ? FS_INVAL : FS_EXIST;
    if (wt.node == wf.node)
        return FS_OK;                   // onto itself: nothing to do
    if (wt.node != NONE && !replace)
        return FS_EXIST;
    // The test of permissions.md §4, as the ext4 backend makes it, before anything moves.
    err = entry_taken(who, wf.dir, wf.node);
    if (err == FS_OK && wt.node != NONE)
        err = entry_taken(who, wt.dir, wt.node);
    if (err == FS_OK && wt.node == NONE && !has_access(who, wt.dir, FS_ACC_W | FS_ACC_X))
        err = FS_ACCES;
    if (err == FS_OK && nd->dir && wf.dir != wt.dir && !has_access(who, wf.node, FS_ACC_W))
        err = FS_ACCES;                 // a directory that goes to another parent is written
    if (err != FS_OK)
        return err;
    if (wt.node != NONE) {
        // Only a file replaces a file: onto a directory FS_ISDIR, a directory onto a file
        // FS_NOTDIR; a directory onto a directory stays FS_EXIST.
        if (node_at(wt.node)->dir)
            return nd->dir ? FS_EXIST : FS_ISDIR;
        if (nd->dir)
            return FS_NOTDIR;
        node_free(wt.node);
        // The file displaced goes through the ext4 backend's removal directory, which the first
        // such call makes in the root: the root's time moves then, and only then.
        if (!rm_dir_made) {
            rm_dir_made = true;
            dir_changed(ROOT);
        }
    } else {
        if (wt.dir_only && !nd->dir)
            return FS_NOTDIR;           // a file can't take a name with '/' after it
        if (nd->dir && wt.dir != ROOT && under(wt.dir, wf.node))
            return FS_INVAL;            // a directory into itself
    }
    idx_del(wf.node);
    nd->parent = wt.dir;
    strcpy(nd->name, wt.name);
    idx_add(wf.node);
    dir_changed(wf.dir);
    if (wt.dir != wf.dir)
        dir_changed(wt.dir);
    return FS_OK;
}

static fs_err_t m_rename(const fs_cred_t *who, const char *from, const char *to) {
    CALL(FS_MEM_RENAME);
    return rename_(who, from, to, false);
}

static fs_err_t m_replace(const fs_cred_t *who, const char *from, const char *to) {
    CALL(FS_MEM_RENAME);
    return rename_(who, from, to, true);
}

// The attribute calls take a directory named by itself too, the root among them.
static fs_err_t m_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime) {
    CALL(FS_MEM_SET_TIMES);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOENT;
    if (!time_held(mtime))
        return FS_INVAL;
    node_at(w.node)->mtime = mtime;
    return FS_OK;
}

static bool m_time_ok(int64_t mtime) {
    return time_held(fs_time_s(mtime));
}

static fs_err_t m_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    CALL(FS_MEM_SET_MODE);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOENT;
    node_at(w.node)->mode = (uint16_t)(mode & 07777);
    return FS_OK;
}

static fs_err_t m_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    CALL(FS_MEM_SET_OWNER);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOENT;
    node_at(w.node)->uid = uid;
    node_at(w.node)->gid = gid;
    return FS_OK;
}

static fs_err_t m_space(uint64_t *total, uint64_t *free_bytes) {
    CALL(FS_MEM_SPACE);
    if (!mounted)
        return FS_NOCARD;
    *total = capacity;
    *free_bytes = capacity - used_bytes;
    return FS_OK;
}

// The inodes are the entries of the table (FS_MEM_ENTRIES), the root's aside.
static fs_err_t m_room(fs_room_t *r) {
    if (!mounted)
        return FS_NOCARD;
    uint32_t used = 0;
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        used += nodes[i].used;
    *r = (fs_room_t){ .total = capacity, .free_bytes = capacity - used_bytes,
                      .inodes = FS_MEM_ENTRIES, .free_inodes = FS_MEM_ENTRIES - used };
    return FS_OK;
}

static fs_card_t m_card_id(void) {
    calls[FS_MEM_CARD_ID]++;
    return card;
}

static fs_err_t m_key_of(const fs_cred_t *who, const char *path, unsigned want, fs_key_t *key) {
    CALL(FS_MEM_KEY_OF);
    walk_t w;
    fs_err_t err = walk(who, path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOENT;
    if (!w.origin && !is_dir(w.node) && (want & 0xFFu))
        err = file_access(who, w.node, want);
    else if (!w.origin && (want & (FS_WANT_REMOVE | FS_WANT_MOVE_FROM | FS_WANT_MOVE_TO)))
        err = entry_taken(who, w.dir, w.node);
    if (err != FS_OK)
        return err;
    *key = key_for(w.node);
    return FS_OK;
}

// --- the volume ------------------------------------------------------------------------------

static void forget_files(void);

// A failure's why: the code's words and the code.
static fs_err_t failed(fs_why_t *why, fs_err_t err) {
    if (why)
        *why = (fs_why_t){ fs_strerror(err), (int)err };
    return err;
}

// The card moves on: every open count goes, and the files with them unless they are kept. A
// card without them is one just formatted: its root has the format's time and no one's mode or
// owner.
static void card_moves(bool keep_files) {
    if (!keep_files) {
        forget_files();
        root_node = (node_t){ .used = true, .dir = true, .mode = 0777, .mtime = clock_stamp() };
        rm_dir_made = false;
    }
    root_opens = 0;
    open_files = 0;
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        nodes[i].opens = 0;
    card++;
}

static fs_mount_t m_mount(fs_why_t *why, const char **kind, const char **refusal) {
    fs_err_t injected;
    if (hit(FS_MEM_MOUNT, &injected)) {
        mounted = false;
        failed(why, injected);
        return FS_MOUNT_FAILED;
    }
    card_moves(true);                   // a mount: every handle from before is stale
    if (refuse_kind) {
        mounted = false;
        *refusal = refuse_kind;
        return FS_MOUNT_REFUSED;
    }
    mounted = true;
    *kind = FS_MEM_KIND;
    return FS_MOUNTED;
}

static void m_unmount(void) {
    calls[FS_MEM_UNMOUNT]++;
    mounted = false;
    card_moves(true);
}

static fs_err_t m_format(void *work, size_t work_len, fs_why_t *why) {
    fs_err_t injected;
    if (hit(FS_MEM_FORMAT, &injected))
        return failed(why, injected);
    if (!work || work_len < FS_MEM_FORMAT_WORK)
        return failed(why, FS_NOMEM);
    mounted = false;
    card_moves(false);
    return FS_OK;
}

static fs_err_t m_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    fs_err_t injected;
    if (hit(FS_MEM_VOLUME, &injected))
        return failed(why, injected);
    if (!mounted)
        return failed(why, FS_NOCARD);
    snprintf(v->kind, sizeof(v->kind), "%s", FS_MEM_KIND);
    v->total = capacity;
    v->unit = FS_MEM_UNIT;
    v->free_bytes = flags & FS_VOLUME_FREE ? capacity - used_bytes : 0;
    return FS_OK;
}

static void m_card_event(fs_card_event_t e) {
    calls[FS_MEM_CARD_EVENT]++;
    last_event = (int)e;
}

const fs_backend_t fs_mem_backend = {
    .open = m_open, .read = m_read, .write = m_write, .seek = m_seek, .tell = m_tell,
    .size = m_size, .file_id = m_file_id, .fstat = m_fstat, .truncate = m_truncate, .sync = m_sync,
    .close = m_close, .set_open = m_set_open, .stat = m_stat, .opendir = m_opendir, .readdir = m_readdir,
    .dir_size = m_dir_size, .dir_id = m_dir_id, .dir_tell = m_dir_tell,
    .dir_seek = m_dir_seek,
    .closedir = m_closedir, .mkdir = m_mkdir, .remove = m_remove, .rename = m_rename,
    .replace = m_replace,
    .set_times = m_set_times, .time_ok = m_time_ok, .set_mode = m_set_mode,
    .set_owner = m_set_owner,
    .space = m_space, .room = m_room, .card_id = m_card_id, .key_of = m_key_of,
    .kind = FS_MEM_KIND, .format_work = FS_MEM_FORMAT_WORK,
    .no_card = { "card not ready", (int)FS_NOCARD }, .mount = m_mount,
    .unmount = m_unmount, .format = m_format, .volume = m_volume, .card_event = m_card_event,
};

// --- the test hooks -------------------------------------------------------------------------

static void forget_files(void) {
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used)
            node_free(i);
    used_bytes = 0;
}

void fs_mem_reset(void) {
    forget_files();
    root_opens = 0;
    open_files = write_opens = 0;
    capacity = FS_MEM_CAPACITY;
    clock_now = (fs_time_t){ 0 };
    memset(calls, 0, sizeof calls);
    memset(fail_at, 0, sizeof fail_at);
    memset(fail_on, 0, sizeof fail_on);
    read_max = 0;
    watcher = NULL;
    dirs_most = 0;
    root_node = (node_t){ .used = true, .dir = true, .mode = 0777 };   // as lwext4 formats it
    rm_dir_made = false;
    mounted = true;
    refuse_kind = NULL;
    last_event = -1;
    card++;
}

void fs_mem_refuse(const char *kind) {
    refuse_kind = kind;
}

bool fs_mem_mounted(void) {
    return mounted;
}

int fs_mem_last_card_event(void) {
    return last_event;
}

void fs_mem_fail(fs_mem_op_t op, unsigned nth, fs_err_t err) {
    fail_at[op] = nth ? calls[op] + nth : 0;
    fail_on[op] = false;
    fail_err[op] = err;
}

void fs_mem_fail_from(fs_mem_op_t op, unsigned nth, fs_err_t err) {
    fs_mem_fail(op, nth, err);
    fail_on[op] = nth != 0;
}

void fs_mem_read_max(size_t n) {
    read_max = n;
}

void fs_mem_watch(fs_mem_watch_fn *fn) {
    watcher = fn;
}

unsigned fs_mem_dirs_open(unsigned *most) {
    unsigned n = root_opens;
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used)
            n += nodes[i].opens;
    if (most)
        *most = dirs_most;
    return n;
}

unsigned fs_mem_calls(fs_mem_op_t op) {
    return calls[op];
}

void fs_mem_set_capacity(uint64_t bytes) {
    capacity = bytes;
}

fs_err_t fs_mem_put(const char *path, const void *data, size_t n) {
    if (!path || !is_sep(*path))
        return FS_INVAL;
    // Each directory on the way, made if missing.
    char dir[1024];
    size_t len = strlen(path);
    if (len >= sizeof dir)
        return FS_NAMETOOLONG;
    for (size_t i = 1; i < len; i++) {
        if (!is_sep(path[i]))
            continue;
        memcpy(dir, path, i);
        dir[i] = 0;
        walk_t w;
        fs_err_t err = walk(NULL, dir, &w);
        if (err != FS_OK)
            return err;
        if (w.node == NONE && node_new(w.dir, w.name, true, NULL) == NONE)
            return FS_NOSPC;
    }
    walk_t w;
    fs_err_t err = walk(NULL, path, &w);
    if (err != FS_OK)
        return err;
    if (w.origin)
        return FS_INVAL;
    if (w.node == NONE) {
        w.node = node_new(w.dir, w.name, false, NULL);
        if (w.node == NONE)
            return FS_NOSPC;
    } else if (nodes[w.node].dir) {
        return FS_ISDIR;
    }
    node_t *nd = &nodes[w.node];
    resize(nd, 0);
    err = resize(nd, n);
    if (err != FS_OK)
        return err;
    if (n)
        memcpy(nd->data, data, n);
    nd->mtime = clock_stamp();
    return FS_OK;
}

fs_err_t fs_mem_get(const char *path, void *buf, size_t cap, size_t *n) {
    *n = 0;
    walk_t w;
    fs_err_t err = named(NULL, path, &w);
    if (err != FS_OK)
        return err;
    const node_t *nd = &nodes[w.node];
    if (nd->dir)
        return FS_ISDIR;
    *n = nd->size;
    if (nd->size)
        memcpy(buf, nd->data, nd->size < cap ? nd->size : cap);
    return FS_OK;
}

void fs_mem_card_change(bool keep_files) {
    card_moves(keep_files);
    if (!keep_files)
        root_node.mtime = (fs_time_t){ 0 };            // another card, formatted some other time: the twin's 0
}

void fs_mem_set_clock(fs_time_t t) {
    clock_now = t;
}

void fs_mem_set_time(int64_t t) {
    clock_now = fs_time_s(t);
}

unsigned fs_mem_open_files(void) {
    return open_files;
}

unsigned fs_mem_write_opens(void) {
    return write_opens;
}

fs_err_t fs_mem_set_size(const char *path, uint64_t size) {
    walk_t w;
    fs_err_t err = named(NULL, path, &w);
    if (err != FS_OK)
        return err;
    if (nodes[w.node].dir)
        return FS_ISDIR;
    nodes[w.node].size_said = size;
    return FS_OK;
}

// Test hook (fs_mem.h): the name of the entry at `path` set as it is, to one no path can spell.
fs_err_t fs_mem_force_name(const char *path, const char *name) {
    walk_t w;
    fs_err_t err = walk(NULL, path, &w);
    if (err != FS_OK)
        return err;
    // No entry (NONE) or the root (ROOT): both below 0.
    if (w.node < 0 || w.node >= FS_MEM_ENTRIES || strlen(name) >= sizeof(nodes[0].name))
        return FS_NOENT;
    idx_del(w.node);
    strcpy(nodes[w.node].name, name);
    idx_add(w.node);
    return FS_OK;
}
