// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's backend in memory (fs_mem.h): an exFAT card as SOS's FatFs backend shows
// it, for host tests. Where FatFs's answer was not obvious, it is read from lib/fatfs's ff.c
// (R0.16) and followed; the choices:
//   - Paths are absolute; '/' and '\' separate, as in FatFs, and empty components are skipped.
//     "." and ".." are skipped where they stand (exFAT has no dot entries: FatFs stays in the
//     directory, follow_path()); a path that ends in one, or "/", names a directory itself,
//     which open, mkdir (FS_EXIST), remove, rename and the attribute calls refuse as FatFs's
//     NS_NONAME does. fs_stat() of it gives the directory, unnamed (FatFs can't stat the root:
//     the FatFs backend answers it the same way).
//   - A name: trailing dots and spaces dropped (nothing left: FS_INVAL); one of "*:<>?|, DEL or
//     a control character is FS_INVAL (FatFs ends the path at a control character instead; no
//     caller relies on that); invalid UTF-8 is FS_INVAL; over 255 UTF-16 units (FF_MAX_LFN; a
//     character above U+FFFF counts 2), FS_NAMETOOLONG. A name kept whose UTF-8 is over 255
//     bytes is listed and stat'd as "?", as FatFs's get_fileinfo() gives it when it doesn't fit
//     FILINFO's fname (FF_LFN_BUF 255). Names match with ASCII case folded; exFAT folds all of
//     Unicode through its up-case table, which no test needs here. fs_name_fold() says the
//     same: ASCII letters to upper case, as FatFs folds them, everything else itself.
//   - A file or a missing name on the way: FS_NOPATH (FatFs never says "not a directory").
//     fs_opendir() of a file or of a missing name: FS_NOPATH, as f_opendir() gives.
//   - Opening a directory: FS_ISDIR, with FS_O_CREATE or without (the FatFs backend asks again
//     after FR_NO_FILE and FR_DENIED). CREATE|EXCL on a file: FS_EXIST.
//   - Removing a non-empty directory: FS_NOTEMPTY. One open as a directory handle is removed or
//     renamed all the same: FatFs's lock knows a directory handle by the directory's own first
//     cluster, and f_unlink() and f_rename() look for its entry in its parent, which never
//     matches (the handle then reads nothing more here: FS_STALE).
//   - Renaming onto another existing name: FS_EXIST; onto the same entry (a change of case):
//     done. A directory moved into itself is not checked (callers do, with samepath).
//   - Space: the capacity holds the files' bytes, without clusters; a write that doesn't fit
//     writes what fits and says FS_NOSPC. A seek past the end of a file open to write extends
//     it with zeros (FS_NOSPC if they don't fit, where FatFs would stop short); open to read,
//     it stops at the end, as f_lseek() does.
//   - A handle knows the file's size from its open on, and changes it by its own writes, seeks
//     and cuts alone, as a FIL keeps objsize: a reader of a log file sees nothing appended after
//     it opened. With fs_mem_entry_sizes(), fs_stat() and fs_readdir() give the size the file's
//     directory entry has, which FatFs writes at f_sync() and f_close() (sync_fs() after
//     FA_MODIFIED) and not at each f_write(): a file being written shows what it had then.
//   - A directory's size: 96 bytes an entry (exFAT's three 32-byte entries for a short name), from
//     fs_dir_size(); fs_stat() and fs_readdir() give a directory 0, as f_stat() and f_readdir()
//     do.
//   - Times: FAT's: 2-second steps from 1980 to 2107. A written file is stamped from the clock
//     (fs_mem_set_time()) at fs_sync() and at its close; a created or emptied one has none until
//     then; a directory is stamped when made, and not when its entries change (decision 21),
//     unless fs_mem_stamp_dirs() asks for ext4's way: then also when an entry is made in it,
//     removed from it, or renamed into or out of it (§4.4).
//     fs_set_times() outside FAT's range is FS_INVAL (§4.4); fs_close_at() with one closes
//     plainly, dated by the clock if written, as fs_fat.c's fat_close() does.
//   - Identity (decision 23): over FatFs, a file's first data cluster, which a file gets with
//     its first byte and loses when cut to empty: so ino comes from a counter when a file first
//     holds data and is 0 while it is empty; gen is 0. A directory gets one when made and keeps
//     it (its first cluster), the root has 0 (FatFs's root DIR has no sclust). Only fs_file_id()
//     and fs_dir_id() give it: fs_stat() and fs_readdir() give 0, as FILINFO has no cluster.
//   - Mode 0644 for a file and 0755 for a directory, uid and gid 0; fs_set_mode() and
//     fs_set_owner() check the name is there and change nothing (§4.5).
//   - The card id moves on at fs_mem_reset() and fs_mem_card_change(); a card change forgets
//     open directories and files, as a mount clears FatFs's lock.
//   - FatFs's lock (FF_FS_LOCK 16), only with fs_mem_own_lock(true), for the layer's tests of a
//     backend that refuses conflicts itself (own_lock, fs_backend.h). Its rules are chk_share()'s
//     and inc_share()'s: 16 objects open at once, files and directories (one more: FS_NFILE,
//     checked before a file is created; the root directory takes none, as f_opendir() locks only
//     a subdirectory); a file open to write (any flag but FS_O_READ, as FatFs counts any mode
//     bit but FA_READ) excludes every other open; any open excludes a writer, and a remove or
//     rename of the file (FS_BUSY). It also does what logreaders.c's link-time wraps do around
//     FatFs: before an open to write (FS_O_WRITE, FS_O_TRUNC, FS_O_EXCL), a remove or a rename
//     of a file in /sys/log, its readers give their lock back, and read on; and every other open
//     (a reader, to logreaders.c) takes one of its 24 records (LOGREADERS_MAX) until it closes,
//     one more being FS_NFILE before anything is looked at. The lookup of a file's key opens it
//     to read as the FatFs backend's does, so it is refused as such an open is. A close that
//     fails still lets go of its lock and record, as f_close()'s wrap does in the firmware
//     (fclose_wrap.c, #494).

#include "fs/fs_mem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/path.h"

#define ROOT (-1)
#define NONE (-2)
#define ENTRY_BYTES 96                  // a directory's size per entry
#define NAME_MAX_BYTES 765              // 255 UTF-16 units of 3 bytes each in UTF-8
#define LOCKS 16                        // FatFs's FF_FS_LOCK
#define READER_RECORDS 24               // logreaders.c's LOGREADERS_MAX: FF_FS_LOCK + 8
#define FAT_MIN 315532800               // 1980-01-01 00:00:00 UTC
#define FAT_MAX 4354819198              // 2107-12-31 23:59:58 UTC

typedef struct {
    bool used, dir;
    int parent;                         // ROOT or an index
    uint32_t serial;                    // this entry's life: a handle's check that it's its own
    uint32_t ino;
    int64_t mtime;
    uint8_t *data;
    size_t size;
    size_t entry_size;                  // the size its directory entry has (fs_mem_entry_sizes())
    uint64_t size_said;                 // fs_mem_set_size()'s, while not 0
    unsigned opens;                     // directory handles open on it
    unsigned lk_readers;                // with the lock: file handles that read it
    bool lk_writer;                     // ... and whether one writes it
    uint32_t lk_gen;                    // moves on when its readers give their lock back
    char name[NAME_MAX_BYTES + 1];
} node_t;

typedef struct {
    int node;
    uint32_t serial;
    uint64_t pos;
    uint64_t size;                      // the file's size as this handle knows it (objsize)
    unsigned flags;
    bool written;                       // since the last stamp: FatFs's FA_MODIFIED
    bool locked;                        // holds the lock (as a writer if flags has more than
                                        //   FS_O_READ), while lk_gen is its node's
    uint32_t lk_gen;
    fs_card_t record;                   // with the lock, a reader: the card its record is on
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
static unsigned root_opens;
static unsigned reader_records;         // with the lock: logreaders.c's records in use
static bool lock_mode;                  // FatFs's lock modelled (fs_mem_own_lock())
static uint64_t capacity = FS_MEM_CAPACITY, used_bytes;
static int64_t clock_now;
static uint32_t serials, inos;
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
static bool entry_sizes;                // fs_mem_entry_sizes()
static unsigned dirs_most;              // fs_mem_dirs_open()'s most
static bool stamp_dirs;                 // fs_mem_stamp_dirs()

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

// fs_mem_watch()'s call, for a handle whose file is still there.
static void watch(fs_mem_op_t op, const fs_file_store_t *s) {
    const mem_file_t *f = cfile_of(s);
    int i = watcher ? live(f->node, f->serial) : -1;
    if (i >= 0)
        watcher(op, (fs_id_t){ nodes[i].ino, 0 }, f->size);
}

static int64_t fat_time(int64_t t) {
    return t < FAT_MIN || t > FAT_MAX ? 0 : t & ~(int64_t)1;
}

// --- names and paths ------------------------------------------------------------------------

static char fold(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool same_name(const char *a, const char *b) {
    for (; *a && fold(*a) == fold(*b); a++, b++) {
    }
    return fold(*a) == fold(*b);
}

// The backend's name_fold (fs_name_fold()): fold() above, in FatFs's direction (upper case),
// so that an order by folded names (glob_compare()) is FatFs's for ASCII.
static uint32_t m_name_fold(uint32_t c) {
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

static bool is_sep(char c) {
    return c == '/' || c == '\\';
}

// One component, `n` bytes at `s`, into `out` as it is kept.
static fs_err_t take_name(const char *s, size_t n, char *out) {
    size_t units = 0;
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3
                   : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (len == 0 || i + len > n)
            return FS_INVAL;
        for (size_t k = 1; k < len; k++)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80)
                return FS_INVAL;
        if (c < 0x20 || c == 0x7F || (c < 0x80 && strchr("\"*:<>?|", c)))
            return FS_INVAL;
        units += len == 4 ? 2 : 1;
        i += len;
    }
    if (units > 255)
        return FS_NAMETOOLONG;
    while (n > 0 && (s[n - 1] == '.' || s[n - 1] == ' '))
        n--;
    if (n == 0)
        return FS_INVAL;
    memcpy(out, s, n);
    out[n] = 0;
    return FS_OK;
}

static int find(int dir, const char *name) {
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used && nodes[i].parent == dir && same_name(nodes[i].name, name))
            return i;
    return NONE;
}

typedef struct {
    int dir;                            // the directory the last name is in
    int node;                           // the entry it names, NONE if missing
    bool origin;                        // a directory itself: node is that directory
    char name[NAME_MAX_BYTES + 1];      // the last name, as kept
} walk_t;

static bool is_dir(int i) {
    return i == ROOT || (i >= 0 && nodes[i].dir);
}

static bool is_dot(const char *s, size_t n) {
    return (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.');
}

static fs_err_t walk(const char *path, walk_t *w) {
    if (!mounted)
        return FS_NOCARD;               // every path call comes through here
    if (!path || !is_sep(*path))
        return FS_INVAL;
    *w = (walk_t){ .dir = ROOT, .node = ROOT, .origin = true };
    bool dots = false;                  // "." or ".." since the last name
    for (const char *p = path;;) {
        while (is_sep(*p))
            p++;
        if (!*p)
            break;
        size_t n = strcspn(p, "/\\");
        if (is_dot(p, n)) {             // stays where it is (exFAT: no dot entries)
            dots = true;
            p += n;
            continue;
        }
        if (!w->origin && !is_dir(w->node))
            return FS_NOPATH;           // a name on the way is missing, or a file
        fs_err_t err = take_name(p, n, w->name);
        if (err != FS_OK)
            return err;
        w->dir = w->node;
        w->node = find(w->dir, w->name);
        w->origin = false;
        dots = false;
        p += n;
    }
    if (dots && !w->origin) {           // "/a/..": the directory a itself
        if (!is_dir(w->node))
            return FS_NOPATH;
        w->origin = true;
    }
    return FS_OK;
}

static uint64_t dir_bytes(int dir) {
    uint64_t n = 0;
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used && nodes[i].parent == dir)
            n++;
    return n * ENTRY_BYTES;
}

static int node_new(int parent, const char *name, bool dir) {
    for (int i = 0; i < FS_MEM_ENTRIES; i++) {
        if (nodes[i].used)
            continue;
        node_t *nd = &nodes[i];
        *nd = (node_t){ .used = true, .dir = dir, .parent = parent, .serial = ++serials };
        strcpy(nd->name, name);
        if (dir) {
            nd->ino = ++inos;
            nd->mtime = fat_time(clock_now);
        }
        return i;
    }
    return NONE;
}

// An entry in directory `dir` changed: with fs_mem_stamp_dirs(), the directory takes the clock's
// time, as the ext4 backend stamps it (§4.4). The root has no date here.
static void dir_changed(int dir) {
    if (stamp_dirs && dir >= 0)
        nodes[dir].mtime = fat_time(clock_now);
}

static void node_free(int i) {
    used_bytes -= nodes[i].size;
    free(nodes[i].data);
    nodes[i] = (node_t){ 0 };
}

// The file's contents become `size` bytes long (new bytes zero), or FS_NOSPC with nothing
// changed.
static fs_err_t resize(node_t *nd, size_t size) {
    if (size > nd->size && size - nd->size > capacity - used_bytes)
        return FS_NOSPC;
    if (size > nd->size) {
        uint8_t *d = realloc(nd->data, size);
        if (!d)
            return FS_NOMEM;
        memset(d + nd->size, 0, size - nd->size);
        nd->data = d;
    }
    used_bytes = used_bytes - nd->size + size;
    nd->size = size;
    nd->size_said = 0;
    if (size == 0)
        nd->ino = 0;                    // no first cluster any more
    else if (nd->ino == 0)
        nd->ino = ++inos;               // the first cluster
    return FS_OK;
}

static void fill_stat(int i, fs_stat_t *st) {
    memset(st, 0, sizeof *st);
    if (i == ROOT) {
        *st = (fs_stat_t){ .kind = FS_KIND_DIR, .mode = 0755 };
        return;
    }
    const node_t *nd = &nodes[i];
    st->kind = nd->dir ? FS_KIND_DIR : FS_KIND_FILE;
    st->size = nd->dir ? 0 : nd->size_said ? nd->size_said : entry_sizes ? nd->entry_size
                                                                       : nd->size;
    st->mtime = nd->mtime;
    st->mode = nd->dir ? 0755 : 0644;
    if (strlen(nd->name) < sizeof st->name)
        strcpy(st->name, nd->name);
    else
        strcpy(st->name, "?");          // get_fileinfo(): the name doesn't fit FILINFO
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
    return (fs_key_t){ .hi = (uint32_t)(i + 1), .lo = nodes[i].serial };
}

// --- FatFs's lock (with fs_mem_own_lock(true)) -----------------------------------------------

static unsigned locks_in_use(void) {
    unsigned n = 0;
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used && (nodes[i].opens || nodes[i].lk_readers || nodes[i].lk_writer))
            n++;
    return n;
}

static bool lock_held(int i) {
    const node_t *nd = &nodes[i];
    return nd->opens || nd->lk_readers || nd->lk_writer;
}

// chk_share(): `acc` 0 to read, 1 to write, 2 to remove or rename. It looks for the entry's
// own slot, which only file handles take: a directory handle's slot is keyed elsewhere (the
// directory's first cluster), so it never conflicts here.
static fs_err_t lock_check(int i, int acc) {
    if (!lock_mode)
        return FS_OK;
    if (nodes[i].lk_readers || nodes[i].lk_writer)
        return acc || nodes[i].lk_writer ? FS_BUSY : FS_OK;
    return acc != 2 && locks_in_use() >= LOCKS ? FS_NFILE : FS_OK;
}

// logreaders.c's writer_at(): before the log's writer changes a file in /sys/log, the file's
// readers give their lock back (and read on).
static void log_release(const char *path, int i) {
    if (lock_mode && !nodes[i].dir && path_is_in_log_dir(path)) {
        nodes[i].lk_readers = 0;
        nodes[i].lk_gen++;
    }
}

// --- files ----------------------------------------------------------------------------------

static fs_err_t m_open(fs_file_store_t *s, const char *path, unsigned flags, fs_key_t *key) {
    if (flags & ~FS_O_READ)
        write_opens++;
    CALL(FS_MEM_OPEN);
    bool reader = !(flags & (FS_O_WRITE | FS_O_TRUNC | FS_O_EXCL));
    if (lock_mode && reader && reader_records >= READER_RECORDS)
        return FS_NFILE;                // logreaders.c's wrap, before the open
    walk_t w;
    fs_err_t err = walk(path, &w);
    if (err != FS_OK)
        return err;
    if (w.origin)
        return FS_INVAL;
    bool written = false;
    int acc = flags & ~FS_O_READ ? 1 : 0;
    if (w.node != NONE) {
        node_t *nd = &nodes[w.node];
        if (flags & (FS_O_WRITE | FS_O_TRUNC | FS_O_EXCL))
            log_release(path, w.node);
        err = lock_check(w.node, acc);
        if (err != FS_OK)
            return err;
        if (nd->dir)
            return FS_ISDIR;
        if ((flags & FS_O_CREATE) && (flags & FS_O_EXCL))
            return FS_EXIST;
        if (flags & FS_O_TRUNC) {
            resize(nd, 0);
            nd->entry_size = 0;
            nd->mtime = 0;
            written = true;
        }
    } else {
        if (!(flags & FS_O_CREATE))
            return FS_NOENT;
        if (lock_mode && locks_in_use() >= LOCKS)
            return FS_NFILE;            // enq_share(), before the entry is made
        w.node = node_new(w.dir, w.name, false);
        if (w.node == NONE)
            return FS_NOSPC;
        dir_changed(w.dir);
        written = true;
    }
    mem_file_t *f = file_of(s);
    *f = (mem_file_t){ .node = w.node, .serial = nodes[w.node].serial, .flags = flags,
                       .size = nodes[w.node].size, .written = written, .locked = lock_mode,
                       .lk_gen = nodes[w.node].lk_gen, .opened_on = card };
    open_files++;
    if (lock_mode && reader) {
        reader_records++;
        f->record = card;
    }
    if (lock_mode && acc)
        nodes[w.node].lk_writer = true;
    else if (lock_mode)
        nodes[w.node].lk_readers++;
    if (flags & FS_O_APPEND)
        f->pos = nodes[w.node].size;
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
    uint64_t end = f->size < nd->size ? f->size : nd->size;
    size_t left = f->pos < end ? (size_t)(end - f->pos) : 0;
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
    if (f->pos > f->size)
        f->size = f->pos;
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
    if (pos > f->size) {
        if (!(f->flags & FS_O_WRITE)) {
            pos = f->size;
        } else {
            if (pos > SIZE_MAX)
                return FS_NOSPC;
            fs_err_t err = pos > nd->size ? resize(nd, (size_t)pos) : FS_OK;
            if (err != FS_OK)
                return err;
            f->size = pos;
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

static uint64_t m_size(const fs_file_store_t *s) {
    calls[FS_MEM_SIZE]++;
    const mem_file_t *f = cfile_of(s);
    return live(f->node, f->serial) < 0 ? 0 : f->size;
}

static fs_err_t m_file_id(const fs_file_store_t *s, fs_id_t *id) {
    CALL(FS_MEM_FILE_ID);
    const mem_file_t *f = cfile_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    *id = (fs_id_t){ nodes[i].ino, 0 };
    return FS_OK;
}

static fs_err_t m_truncate(fs_file_store_t *s) {
    watch(FS_MEM_TRUNCATE, s);
    CALL(FS_MEM_TRUNCATE);
    mem_file_t *f = file_of(s);
    int i = live(f->node, f->serial);
    if (i < 0)
        return FS_STALE;
    if (f->pos < nodes[i].size) {
        resize(&nodes[i], (size_t)f->pos);
        f->written = true;
    }
    if (f->pos < f->size)
        f->size = f->pos;
    return FS_OK;
}

// The directory entry written, as f_sync() and f_close() write it: the time if the handle
// wrote, and the size.
static void stamp(mem_file_t *f, int i) {
    if (f->written)
        nodes[i].mtime = fat_time(clock_now);
    if (f->written || (f->flags & ~FS_O_READ))
        nodes[i].entry_size = nodes[i].size;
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

// A close set to fail fails after it has let go of the file (fclose_wrap.c).
static fs_err_t m_close(fs_file_store_t *s, const int64_t *mtime) {
    fs_err_t result = FS_OK;
    watch(FS_MEM_CLOSE, s);
    hit(FS_MEM_CLOSE, &result);
    mem_file_t *f = file_of(s);
    if (f->record && f->record == card && reader_records)
        reader_records--;
    f->record = 0;
    if (f->opened_on == card && open_files)
        open_files--;
    f->opened_on = 0;
    int i = live(f->node, f->serial);
    if (i < 0)
        return result;                  // a revoked reader's file, removed since: nothing to do
    if (mtime && fat_time(*mtime)) {
        nodes[i].mtime = fat_time(*mtime);
        nodes[i].entry_size = nodes[i].size;
    } else {
        stamp(f, i);                    // a date FAT can't hold: a plain close (fat_close())
    }
    if (f->locked && (f->flags & ~FS_O_READ))
        nodes[i].lk_writer = false;
    else if (f->locked && f->lk_gen == nodes[i].lk_gen && nodes[i].lk_readers)
        nodes[i].lk_readers--;
    f->node = NONE;
    return result;
}

// --- names and directories ------------------------------------------------------------------

static fs_err_t m_stat(const char *path, fs_stat_t *st) {
    CALL(FS_MEM_STAT);
    walk_t w;
    fs_err_t err = walk(path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE)
        return FS_NOENT;
    fill_stat(w.node, st);
    if (w.origin)
        st->name[0] = 0;
    return FS_OK;
}

static fs_err_t m_opendir(fs_dir_store_t *s, const char *path) {
    CALL(FS_MEM_OPENDIR);
    walk_t w;
    fs_err_t err = walk(path, &w);
    if (err != FS_OK)
        return err;
    if (w.node == NONE || (w.node != ROOT && !nodes[w.node].dir))
        return FS_NOPATH;
    if (lock_mode && w.node != ROOT && !lock_held(w.node) && locks_in_use() >= LOCKS)
        return FS_NFILE;                // inc_share() finds no slot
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

static fs_err_t m_readdir(fs_dir_store_t *s, fs_stat_t *st) {
    CALL(FS_MEM_READDIR);
    mem_dir_t *d = dir_of(s);
    if (live(d->node, d->serial) == NONE)
        return FS_STALE;
    st->name[0] = 0;
    for (; d->pos < FS_MEM_ENTRIES; d->pos++) {
        const node_t *nd = &nodes[d->pos];
        if (nd->used && nd->parent == d->node) {
            fill_stat((int)d->pos++, st);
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
    *id = (fs_id_t){ i == ROOT ? 0 : nodes[i].ino, 0 };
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

static fs_err_t m_mkdir(const char *path) {
    CALL(FS_MEM_MKDIR);
    walk_t w;
    fs_err_t err = walk(path, &w);
    if (err != FS_OK)
        return err;
    if (w.node != NONE)
        return FS_EXIST;                // the origin too: f_mkdir() finds it there
    if (node_new(w.dir, w.name, true) == NONE)
        return FS_NOSPC;
    dir_changed(w.dir);
    return FS_OK;
}

static bool has_entries(int dir) {
    for (int i = 0; i < FS_MEM_ENTRIES; i++)
        if (nodes[i].used && nodes[i].parent == dir)
            return true;
    return false;
}

// The entry a path names, for remove, rename and the attribute calls: not a directory itself.
static fs_err_t named(const char *path, walk_t *w) {
    fs_err_t err = walk(path, w);
    if (err != FS_OK)
        return err;
    if (w->origin)
        return FS_INVAL;
    return w->node == NONE ? FS_NOENT : FS_OK;
}

static fs_err_t m_remove(const char *path) {
    CALL(FS_MEM_REMOVE);
    walk_t w;
    fs_err_t err = named(path, &w);
    if (err != FS_OK)
        return err;
    node_t *nd = &nodes[w.node];
    log_release(path, w.node);
    err = lock_check(w.node, 2);
    if (err != FS_OK)
        return err;
    if (nd->dir && has_entries(w.node))
        return FS_NOTEMPTY;
    node_free(w.node);
    dir_changed(w.dir);
    return FS_OK;
}

static fs_err_t m_rename(const char *from, const char *to) {
    CALL(FS_MEM_RENAME);
    walk_t wf, wt;
    fs_err_t err = named(from, &wf);
    if (err != FS_OK)
        return err;
    // The source first, as f_rename() checks its lock before it looks at the new name.
    node_t *nd = &nodes[wf.node];
    log_release(from, wf.node);
    err = lock_check(wf.node, 2);
    if (err != FS_OK)
        return err;
    err = walk(to, &wt);
    if (err != FS_OK)
        return err;
    if (wt.origin || (wt.node != NONE && wt.node != wf.node))
        return FS_EXIST;
    nd->parent = wt.dir;
    strcpy(nd->name, wt.name);
    dir_changed(wf.dir);
    if (wt.dir != wf.dir)
        dir_changed(wt.dir);
    return FS_OK;
}

static fs_err_t m_set_times(const char *path, int64_t mtime) {
    CALL(FS_MEM_SET_TIMES);
    walk_t w;
    fs_err_t err = named(path, &w);
    if (err != FS_OK)
        return err;
    if (fat_time(mtime) == 0)
        return FS_INVAL;
    nodes[w.node].mtime = fat_time(mtime);
    return FS_OK;
}

static bool m_time_ok(int64_t mtime) {
    return fat_time(mtime) != 0;
}

static fs_err_t m_set_mode(const char *path, unsigned mode) {
    (void)mode;
    CALL(FS_MEM_SET_MODE);
    walk_t w;
    return named(path, &w);
}

static fs_err_t m_set_owner(const char *path, uint16_t uid, uint16_t gid) {
    (void)uid;
    (void)gid;
    CALL(FS_MEM_SET_OWNER);
    walk_t w;
    return named(path, &w);
}

static fs_err_t m_space(uint64_t *total, uint64_t *free_bytes) {
    CALL(FS_MEM_SPACE);
    if (!mounted)
        return FS_NOCARD;
    *total = capacity;
    *free_bytes = capacity - used_bytes;
    return FS_OK;
}

static fs_card_t m_card_id(void) {
    calls[FS_MEM_CARD_ID]++;
    return card;
}

// With the lock, as the FatFs backend's lookup, which opens the file to read (logreaders.c's
// probe): a file open to write is FS_BUSY, and one holding no slot needs a free one (FS_NFILE).
static fs_err_t m_key_of(const char *path, fs_key_t *key) {
    CALL(FS_MEM_KEY_OF);
    walk_t w;
    fs_err_t err = named(path, &w);
    if (err != FS_OK)
        return err;
    if (lock_mode && !nodes[w.node].dir) {
        err = lock_check(w.node, 0);
        if (err != FS_OK)
            return err;
    }
    *key = key_for(w.node);
    return FS_OK;
}

// The two tables differ only in own_lock: fs_mem_own_lock() picks one.
// --- the volume ------------------------------------------------------------------------------

static void forget_files(void);

// A failure's why, as FatFs's backend gives FRESULT_str() and the FRESULT: here the code's
// words and the code.
static fs_err_t failed(fs_why_t *why, fs_err_t err) {
    if (why)
        *why = (fs_why_t){ fs_strerror(err), (int)err };
    return err;
}

// The card moves on: every lock and open count goes (a mount starts FatFs's lock afresh), and
// the files with them unless they are kept.
static void card_moves(bool keep_files) {
    if (!keep_files)
        forget_files();
    root_opens = 0;
    reader_records = 0;
    open_files = 0;
    for (int i = 0; i < FS_MEM_ENTRIES; i++) {
        nodes[i].opens = nodes[i].lk_readers = 0;
        nodes[i].lk_writer = false;
    }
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

#define MEM_OPS                                                                             \
    .open = m_open, .read = m_read, .write = m_write, .seek = m_seek, .tell = m_tell,       \
    .size = m_size, .file_id = m_file_id, .truncate = m_truncate, .sync = m_sync,           \
    .close = m_close, .stat = m_stat, .opendir = m_opendir, .readdir = m_readdir,           \
    .dir_size = m_dir_size, .dir_id = m_dir_id, .dir_tell = m_dir_tell, .dir_seek = m_dir_seek,                 \
    .closedir = m_closedir, .mkdir = m_mkdir, .remove = m_remove, .rename = m_rename,       \
    .set_times = m_set_times, .time_ok = m_time_ok, .set_mode = m_set_mode,                 \
    .set_owner = m_set_owner,                                                               \
    .space = m_space, .card_id = m_card_id, .key_of = m_key_of, .name_fold = m_name_fold,   \
    .kind = FS_MEM_KIND, .format_work = FS_MEM_FORMAT_WORK,                                  \
    .no_card = { "card not ready", (int)FS_NOCARD }, .mount = m_mount,                      \
    .unmount = m_unmount, .format = m_format, .volume = m_volume, .card_event = m_card_event

const fs_backend_t fs_mem_backend = { .own_lock = false, MEM_OPS };
static const fs_backend_t mem_backend_locking = { .own_lock = true, MEM_OPS };

const fs_backend_t *fs_mem_own_lock(bool on) {
    lock_mode = on;
    return on ? &mem_backend_locking : &fs_mem_backend;
}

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
    reader_records = 0;
    open_files = write_opens = 0;
    lock_mode = false;
    capacity = FS_MEM_CAPACITY;
    clock_now = 0;
    memset(calls, 0, sizeof calls);
    memset(fail_at, 0, sizeof fail_at);
    memset(fail_on, 0, sizeof fail_on);
    read_max = 0;
    watcher = NULL;
    entry_sizes = false;
    dirs_most = 0;
    stamp_dirs = false;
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

void fs_mem_stamp_dirs(bool on) {
    stamp_dirs = on;
}

void fs_mem_entry_sizes(bool on) {
    entry_sizes = on;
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
        fs_err_t err = walk(dir, &w);
        if (err != FS_OK)
            return err;
        if (w.node == NONE && node_new(w.dir, w.name, true) == NONE)
            return FS_NOSPC;
    }
    walk_t w;
    fs_err_t err = walk(path, &w);
    if (err != FS_OK)
        return err;
    if (w.origin)
        return FS_INVAL;
    if (w.node == NONE) {
        w.node = node_new(w.dir, w.name, false);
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
    nd->entry_size = n;
    nd->mtime = fat_time(clock_now);
    return FS_OK;
}

fs_err_t fs_mem_get(const char *path, void *buf, size_t cap, size_t *n) {
    *n = 0;
    walk_t w;
    fs_err_t err = named(path, &w);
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
}

void fs_mem_set_time(int64_t t) {
    clock_now = t;
}

unsigned fs_mem_open_files(void) {
    return open_files;
}

unsigned fs_mem_write_opens(void) {
    return write_opens;
}

fs_err_t fs_mem_set_size(const char *path, uint64_t size) {
    walk_t w;
    fs_err_t err = named(path, &w);
    if (err != FS_OK)
        return err;
    if (nodes[w.node].dir)
        return FS_ISDIR;
    nodes[w.node].size_said = size;
    return FS_OK;
}
