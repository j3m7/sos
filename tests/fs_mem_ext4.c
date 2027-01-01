// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// fs_mem.h's test hooks over the lwext4 backend (src/fs/fs_ext4.c) on an ext4 RAM disk, so that
// a caller's tests written over the backend in memory build a second time over ext4 unchanged
// (#1268; docs/design/ext4.md §8, item 3). Linked in place of src/fs/fs_mem.c: fs_mem_backend is
// the ext4 backend wrapped, and the hooks act on the wrapper and the image.
//
//   - fs_mem_reset(): the last image let go and checked with `e2fsck -fn` (damage fails the run),
//     the image as just formatted put back and mounted (a new card id), the clock at 0, every
//     count and failure cleared, the capacity back to FS_MEM_CAPACITY.
//   - Failures, counts, the read limit, the watch, open files and directories: in the wrapper,
//     with fs_mem.c's rules (a failed call changes nothing, but a close lets go of the file).
//   - The capacity: as fs_mem counts it, the files' bytes (no blocks, no metadata), kept in a
//     ledger the wrapper moves at each write, truncate, emptying open, seek past the end, removal
//     and put. space() gives that card. A write past it is short with FS_NOSPC; a writer's seek
//     or a put past it is FS_NOSPC (a put leaves the file empty, as fs_mem's does).
//   - fs_mem_put(), fs_mem_get(): lwext4 itself, beside the layer; put stamps with the clock.
//   - fs_mem_card_change(): unmounted and mounted again, the same image or the formatted one.
//   - fs_mem_set_size(): a size past the file's bytes is the inode's size set beside lwext4,
//     without blocks (a sparse file): handles see zeros past the bytes, where fs_mem's see only
//     the bytes it holds. 0 changes nothing (fs_mem's override cleared); a size below the bytes
//     has no counterpart (an inode can't say less than its blocks hold) and stops the run. The
//     ledger keeps the real bytes until the file is removed, emptied or put again; writing to
//     it stops the run (ext4 would write past the size it was given).
//   - fs_mem_refuse(): ext4 refuses only what its shape check refuses: a test that asks stops
//     the run, naming the hook.
//
// And one thing fs_mem has no counterpart for: power cuts, from the image's recorded writes
// (fs_mem_ext4.h).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ext4.h>
#include <ext4_fs.h>
#include <ext4_inode.h>

#include "ext4_ramdisk.h"
#include "fs_mem_ext4.h"
#include "fs/ext4_format.h"
#include "fs/fs_ext4.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"

#define IMAGE_BYTES (96u << 20)

static ramdisk_t rd;                   // after start(): the formatted image is the one kept
static uint64_t used_bytes;            // the files' bytes, as fs_mem counts them
static fs_time_t clock_now;
static bool started;

static unsigned calls[FS_MEM_OPS];
static unsigned fail_at[FS_MEM_OPS];
static bool fail_on[FS_MEM_OPS];       // every call from fail_at on
static fs_err_t fail_err[FS_MEM_OPS];
static size_t read_max;
static fs_mem_watch_fn *watch;
static unsigned dirs_now, dirs_most, files_now, write_opens;
static uint64_t capacity;
static bool mounted_now;
static int last_event;

// The handles open to write, as fs_mem's seek tells them apart: only a writer grows a file.
#define WRITERS 32
static const fs_file_store_t *writers[WRITERS];

// The files fs_mem_set_size() grew, with their real bytes: the ledger counts those.
#define FAKED 8
static struct {
    uint32_t ino;
    uint64_t bytes;
} faked[FAKED];
static unsigned faked_n;

static fs_time_t now(void) {
    return clock_now;
}

static void unsupported(const char *hook) {
    fprintf(stderr, "fs_mem_ext4: %s has no ext4 counterpart: branch the test on the backend\n",
            hook);
    exit(1);
}

// --- the wrapper ------------------------------------------------------------------------------

static bool hit(fs_mem_op_t op, fs_err_t *err) {
    calls[op]++;
    if (fail_at[op] && calls[op] >= fail_at[op]) {
        if (!fail_on[op] && calls[op] > fail_at[op])
            return false;
        if (!fail_on[op])
            fail_at[op] = 0;
        *err = fail_err[op];
        return true;
    }
    return false;
}

static void watched(fs_mem_op_t op, const fs_file_store_t *f) {
    if (!watch)
        return;
    fs_id_t id = { 0 };
    (void)fs_ext4_backend.file_id(f, &id);
    watch(op, id, fs_ext4_backend.size(f));
}

static uint32_t ino_of(const char *path) {
    ext4_file f;
    if (ext4_fopen2(&f, path, O_RDONLY) != EOK)
        return 0;
    uint32_t ino = f.inode;
    ext4_fclose(&f);
    return ino;
}

static int faked_at(uint32_t ino) {
    for (unsigned i = 0; ino && i < faked_n; i++)
        if (faked[i].ino == ino)
            return (int)i;
    return -1;
}

// The file at `path` is gone or emptied: a size fs_mem_set_size() gave it goes too.
static void unfake(uint32_t ino) {
    int i = faked_at(ino);
    if (i >= 0)
        faked[i] = faked[--faked_n];
}

// The size of the file at `path`, 0 when there is none or it isn't a file: its real bytes when
// fs_mem_set_size() grew it.
static uint64_t file_size(const char *path) {
    fs_stat_t st;
    if (fs_ext4_backend.stat(NULL, path, &st) != FS_OK || st.kind != FS_KIND_FILE)
        return 0;
    int i = faked_n ? faked_at(ino_of(path)) : -1;
    return i >= 0 ? faked[i].bytes : st.size;
}

// A writer on a file fs_mem_set_size() grew: ext4 would write past the size it was given.
static void no_faked_writer(const fs_file_store_t *f) {
    fs_id_t id = { 0 };
    if (faked_n && fs_ext4_backend.file_id(f, &id) == FS_OK && faked_at(id.ino) >= 0)
        unsupported("writing a file fs_mem_set_size() grew");
}

static bool is_writer(const fs_file_store_t *f) {
    for (unsigned i = 0; i < WRITERS; i++)
        if (writers[i] == f)
            return true;
    return false;
}

static void set_writer(const fs_file_store_t *f, bool on) {
    for (unsigned i = 0; i < WRITERS; i++) {
        if (on ? writers[i] == NULL : writers[i] == f) {
            writers[i] = on ? f : NULL;
            return;
        }
    }
    if (on)
        unsupported("more than 32 files open to write");
}

static uint64_t room_left(void) {
    return capacity > used_bytes ? capacity - used_bytes : 0;
}

static void ledger(uint64_t before, uint64_t after) {
    used_bytes = used_bytes - (before < used_bytes ? before : used_bytes) + after;
}

static fs_err_t w_open(fs_file_store_t *f, const fs_cred_t *who, const char *path, unsigned flags,
                       fs_key_t *key) {
    fs_err_t err;
    if (flags & ~(FS_O_READ | FS_O_EXEC | FS_O_YIELD))
        write_opens++;
    if (hit(FS_MEM_OPEN, &err))
        return err;
    uint64_t before = flags & FS_O_TRUNC ? file_size(path) : 0;
    err = fs_ext4_backend.open(f, who, path, flags, key);
    if (err == FS_OK) {
        files_now++;
        set_writer(f, false);                      // a handle the layer dropped unclosed
        if (flags & FS_O_WRITE)
            set_writer(f, true);
        if (flags & FS_O_TRUNC) {
            ledger(before, fs_ext4_backend.size(f));
            fs_id_t id = { 0 };
            if (faked_n && fs_ext4_backend.file_id(f, &id) == FS_OK)
                unfake(id.ino);
        }
    }
    return err;
}

static fs_err_t w_read(fs_file_store_t *f, void *buf, size_t n, size_t *got) {
    fs_err_t err;
    watched(FS_MEM_READ, f);
    if (hit(FS_MEM_READ, &err)) {
        *got = 0;
        return err;
    }
    return fs_ext4_backend.read(f, buf, read_max && n > read_max ? read_max : n, got);
}

static fs_err_t w_write(fs_file_store_t *f, const void *buf, size_t n, size_t *put) {
    fs_err_t err;
    watched(FS_MEM_WRITE, f);
    if (hit(FS_MEM_WRITE, &err)) {
        *put = 0;
        return err;
    }
    no_faked_writer(f);
    // The capacity, as fs_mem's: the bytes over the file's own, and what fits past its end; the
    // rest FS_NOSPC. A writer's position never passes the end.
    uint64_t pos = fs_ext4_backend.tell(f), size = fs_ext4_backend.size(f);
    uint64_t left = room_left();
    size_t room = n;
    if (pos + n > size && pos + n - size > left)
        room = size + left > pos ? (size_t)(size + left - pos) : 0;
    err = fs_ext4_backend.write(f, buf, room, put);
    ledger(size, fs_ext4_backend.size(f));
    if (err == FS_OK && room < n)
        err = FS_NOSPC;
    return err;
}

static fs_err_t w_seek(fs_file_store_t *f, uint64_t pos) {
    fs_err_t err;
    watched(FS_MEM_SEEK, f);
    if (hit(FS_MEM_SEEK, &err))
        return err;
    uint64_t before = fs_ext4_backend.size(f);
    if (pos > before && is_writer(f)) {             // fs_mem's resize(): the zeros must fit
        no_faked_writer(f);
        if (pos - before > room_left())
            return FS_NOSPC;
    }
    err = fs_ext4_backend.seek(f, pos);             // past the end of a writer: zeros
    ledger(before, fs_ext4_backend.size(f));
    return err;
}

static uint64_t w_tell(const fs_file_store_t *f) {
    calls[FS_MEM_TELL]++;
    return fs_ext4_backend.tell(f);
}

static uint64_t w_size(const fs_file_store_t *f) {
    calls[FS_MEM_SIZE]++;
    return fs_ext4_backend.size(f);
}

static fs_err_t w_file_id(const fs_file_store_t *f, fs_id_t *id) {
    fs_err_t err;
    return hit(FS_MEM_FILE_ID, &err) ? err : fs_ext4_backend.file_id(f, id);
}

static fs_err_t w_fstat(const fs_file_store_t *f, fs_stat_t *st) {
    fs_err_t err;
    return hit(FS_MEM_FSTAT, &err) ? err : fs_ext4_backend.fstat(f, st);
}

static fs_err_t w_truncate(fs_file_store_t *f) {
    fs_err_t err;
    watched(FS_MEM_TRUNCATE, f);
    if (hit(FS_MEM_TRUNCATE, &err))
        return err;
    no_faked_writer(f);
    uint64_t before = fs_ext4_backend.size(f);
    err = fs_ext4_backend.truncate(f);
    ledger(before, fs_ext4_backend.size(f));
    return err;
}

static fs_err_t w_sync(fs_file_store_t *f) {
    fs_err_t err;
    watched(FS_MEM_SYNC, f);
    return hit(FS_MEM_SYNC, &err) ? err : fs_ext4_backend.sync(f);
}

static fs_err_t w_sync_all(bool reset) {
    return fs_ext4_backend.sync_all(reset);
}

static fs_err_t w_close(fs_file_store_t *f, const fs_time_t *mtime, unsigned mode) {
    fs_err_t err;
    watched(FS_MEM_CLOSE, f);
    bool fail = hit(FS_MEM_CLOSE, &err);
    // The file let go either way; a close that fails gives it no mode, as fs_mem.c's.
    fs_err_t closed = fs_ext4_backend.close(f, mtime, fail ? FS_CLOSE_KEEPS_MODE : mode);
    set_writer(f, false);
    if (files_now)
        files_now--;
    return fail ? err : closed;
}

static fs_err_t w_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    fs_err_t err;
    return hit(FS_MEM_STAT, &err) ? err : fs_ext4_backend.stat(who, path, st);
}

static fs_err_t w_opendir(fs_dir_store_t *d, const fs_cred_t *who, const char *path) {
    fs_err_t err;
    if (hit(FS_MEM_OPENDIR, &err))
        return err;
    err = fs_ext4_backend.opendir(d, who, path);
    if (err == FS_OK && ++dirs_now > dirs_most)
        dirs_most = dirs_now;
    return err;
}

static fs_err_t w_readdir(fs_dir_store_t *d, fs_stat_t *st, bool names) {
    fs_err_t err;
    return hit(FS_MEM_READDIR, &err) ? err : fs_ext4_backend.readdir(d, st, names);
}

static uint64_t w_dir_size(const fs_dir_store_t *d) {
    calls[FS_MEM_DIR_SIZE]++;
    return fs_ext4_backend.dir_size(d);
}

static fs_err_t w_dir_id(const fs_dir_store_t *d, fs_id_t *id) {
    fs_err_t err;
    return hit(FS_MEM_DIR_ID, &err) ? err : fs_ext4_backend.dir_id(d, id);
}

static uint64_t w_dir_tell(const fs_dir_store_t *d) {
    calls[FS_MEM_DIR_TELL]++;
    return fs_ext4_backend.dir_tell(d);
}

static fs_err_t w_dir_seek(fs_dir_store_t *d, uint64_t pos) {
    fs_err_t err;
    return hit(FS_MEM_DIR_SEEK, &err) ? err : fs_ext4_backend.dir_seek(d, pos);
}

static fs_err_t w_closedir(fs_dir_store_t *d) {
    fs_err_t err;
    bool fail = hit(FS_MEM_CLOSEDIR, &err);
    fs_err_t closed = fs_ext4_backend.closedir(d);
    if (dirs_now)
        dirs_now--;
    return fail ? err : closed;
}

static fs_err_t w_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    fs_err_t err;
    return hit(FS_MEM_MKDIR, &err) ? err : fs_ext4_backend.mkdir(who, path, flags);
}

static fs_err_t w_remove(const fs_cred_t *who, const char *path) {
    fs_err_t err;
    if (hit(FS_MEM_REMOVE, &err))
        return err;
    uint64_t before = file_size(path);
    uint32_t ino = faked_n ? ino_of(path) : 0;
    err = fs_ext4_backend.remove(who, path);
    if (err == FS_OK) {
        ledger(before, 0);
        unfake(ino);
    }
    return err;
}

static fs_err_t w_rename(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err;
    return hit(FS_MEM_RENAME, &err) ? err : fs_ext4_backend.rename(who, from, to);
}

static fs_err_t w_background(bool *more) {
    return fs_ext4_backend.background(more);
}

// A replace counts as a rename, as the card in memory has it.
static fs_err_t w_replace(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err;
    return hit(FS_MEM_RENAME, &err) ? err : fs_ext4_backend.replace(who, from, to);
}

static fs_err_t w_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime) {
    fs_err_t err;
    return hit(FS_MEM_SET_TIMES, &err) ? err : fs_ext4_backend.set_times(who, path, mtime);
}

static fs_err_t w_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    fs_err_t err;
    return hit(FS_MEM_SET_MODE, &err) ? err : fs_ext4_backend.set_mode(who, path, mode);
}

static fs_err_t w_set_open(fs_file_store_t *f, const fs_time_t *mtime, unsigned mode) {
    fs_err_t err;
    return hit(FS_MEM_SET_MODE, &err) ? err : fs_ext4_backend.set_open(f, mtime, mode);
}

static fs_err_t w_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    fs_err_t err;
    return hit(FS_MEM_SET_OWNER, &err) ? err : fs_ext4_backend.set_owner(who, path, uid, gid);
}

// fs_mem's card of `capacity` bytes: its total, and what is left of it.
static fs_err_t w_space(uint64_t *total, uint64_t *free_bytes) {
    fs_err_t err;
    if (hit(FS_MEM_SPACE, &err))
        return err;
    uint64_t t = 0, f = 0;
    err = fs_ext4_backend.space(&t, &f);
    if (err != FS_OK)
        return err;
    *total = capacity;
    *free_bytes = capacity > used_bytes ? capacity - used_bytes : 0;
    if (*free_bytes > f)
        *free_bytes = f;
    return FS_OK;
}

static fs_card_t w_card_id(void) {
    calls[FS_MEM_CARD_ID]++;
    return fs_ext4_backend.card_id();
}

static fs_err_t w_key_of(const fs_cred_t *who, const char *path, unsigned want, fs_key_t *key) {
    fs_err_t err;
    return hit(FS_MEM_KEY_OF, &err) ? err : fs_ext4_backend.key_of(who, path, want, key);
}

static fs_mount_t w_mount(fs_why_t *why, const char **kind, const char **refusal) {
    fs_err_t err;
    if (hit(FS_MEM_MOUNT, &err)) {
        if (why)
            *why = (fs_why_t){ fs_strerror(err), (int)err };
        fs_ext4_backend.unmount();                  // a failed mount leaves nothing mounted
        mounted_now = false;
        dirs_now = files_now = 0;
        memset(writers, 0, sizeof writers);
        return FS_MOUNT_FAILED;
    }
    fs_mount_t m = fs_ext4_backend.mount(why, kind, refusal);
    mounted_now = m == FS_MOUNTED;
    dirs_now = files_now = 0;
    memset(writers, 0, sizeof writers);
    return m;
}

static void w_unmount(void) {
    calls[FS_MEM_UNMOUNT]++;
    fs_ext4_backend.unmount();
    mounted_now = false;
    dirs_now = files_now = 0;
    memset(writers, 0, sizeof writers);
}

static fs_err_t w_format(void *work, size_t work_len, fs_why_t *why) {
    fs_err_t err;
    if (hit(FS_MEM_FORMAT, &err)) {
        if (why)
            *why = (fs_why_t){ fs_strerror(err), (int)err };
        return err;
    }
    mounted_now = false;
    used_bytes = 0;
    faked_n = 0;
    return fs_ext4_backend.format(work, work_len, why);
}

static fs_err_t w_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    fs_err_t err;
    if (hit(FS_MEM_VOLUME, &err)) {
        if (why)
            *why = (fs_why_t){ fs_strerror(err), (int)err };
        return err;
    }
    return fs_ext4_backend.volume(v, flags, why);
}

static bool w_time_ok(int64_t mtime) {
    return fs_ext4_backend.time_ok(mtime);
}

static void w_card_event(fs_card_event_t e) {
    calls[FS_MEM_CARD_EVENT]++;
    last_event = (int)e;
    fs_ext4_backend.card_event(e);
}

static void w_call_done(void) {
    fs_ext4_backend.call_done();
}

static bool w_read_only(void) {
    return fs_ext4_backend.read_only();
}

const fs_backend_t fs_mem_backend = {
    .read_only = w_read_only,
    .open = w_open, .read = w_read, .write = w_write, .seek = w_seek, .tell = w_tell,
    .size = w_size, .file_id = w_file_id, .fstat = w_fstat, .truncate = w_truncate, .sync = w_sync,
    .sync_all = w_sync_all, .close = w_close, .set_open = w_set_open, .stat = w_stat, .opendir = w_opendir, .readdir = w_readdir,
    .dir_size = w_dir_size, .dir_id = w_dir_id, .dir_tell = w_dir_tell, .dir_seek = w_dir_seek,
    .closedir = w_closedir, .mkdir = w_mkdir, .remove = w_remove, .rename = w_rename,
    .replace = w_replace,
    .set_times = w_set_times, .time_ok = w_time_ok, .set_mode = w_set_mode,
    .set_owner = w_set_owner,
    .space = w_space, .card_id = w_card_id, .key_of = w_key_of,
    .kind = "ext4", .format_work = 0, .no_card = { "card not ready", 19 },
    .mount = w_mount, .unmount = w_unmount, .format = w_format, .volume = w_volume,
    .card_event = w_card_event, .background = w_background, .call_done = w_call_done,
};

// --- the image --------------------------------------------------------------------------------

static void mount_or_die(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_ext4_backend.mount(&why, &kind, &refusal) != FS_MOUNTED) {
        fprintf(stderr, "fs_mem_ext4: the RAM disk doesn't mount: %s (%d) %s\n",
                why.words ? why.words : "", why.code, refusal);
        exit(1);
    }
    mounted_now = true;
}

// The image let go, and e2fsck's word on it: every test must leave a clean volume.
static int check_image(void) {
    fs_ext4_backend.unmount();
    if (!ramdisk_have_e2fsck())
        return 0;
    static char out[4096];
    int status = ramdisk_e2fsck(&rd, out, sizeof out);
    if (status != 0)
        fprintf(stderr, "fs_mem_ext4: e2fsck -fn says %d:\n%s\n", status, out);
    return status;
}

static void at_exit(void) {
    if (started && check_image() != 0)
        _exit(1);
}

static void damaged(void) {
    started = false;                                // said once: not again at exit
    fprintf(stderr, "fs_mem_ext4: the test before this reset left the image damaged\n");
    exit(1);
}

static void start(void) {
    if (!ramdisk_open(&rd, IMAGE_BYTES)) {
        fprintf(stderr, "fs_mem_ext4: no memory for the RAM disk\n");
        exit(1);
    }
    fs_ext4_device_t dev = {
        .bd = &rd.bd,
        .params = &ext4_format_default,
        .bytes = IMAGE_BYTES,
        .read = ramdisk_shape_read,
        .read_ctx = &rd,
        .now = now,
    };
    fs_ext4_attach(&dev);
    fs_why_t why = { 0 };
    if (fs_ext4_backend.format(NULL, 0, &why) != FS_OK) {
        fprintf(stderr, "fs_mem_ext4: the format failed: %s (%d)\n",
                why.words ? why.words : "", why.code);
        exit(1);
    }
    if (!ramdisk_keep(&rd)) {
        fprintf(stderr, "fs_mem_ext4: the formatted image can't be kept\n");
        exit(1);
    }
    started = true;
    atexit(at_exit);
}

// --- power cuts (fs_mem_ext4.h) -----------------------------------------------------------------

typedef struct {
    uint64_t sector;
    uint32_t count;
    uint8_t *data;
} cut_write_t;

static cut_write_t *record;
static size_t record_n, record_cap;
static bool recording;
static bool record_held;                        // the RAM disk's mark is this record's start

static void on_write(void *ctx, uint64_t sector, uint32_t count, const void *buf) {
    (void)ctx;
    if (!recording)
        return;
    if (record_n == record_cap) {
        record_cap = record_cap ? record_cap * 2 : 1024;
        record = realloc(record, record_cap * sizeof *record);
    }
    uint8_t *data = record ? malloc(count * 512u) : NULL;
    if (!data) {
        fprintf(stderr, "fs_mem_ext4: no memory for the record of writes\n");
        exit(1);
    }
    memcpy(data, buf, count * 512u);
    record[record_n++] = (cut_write_t){ sector, count, data };
}

static void record_drop(void) {
    for (size_t i = 0; i < record_n; i++)
        free(record[i].data);
    record_n = 0;
    recording = false;
    record_held = false;
}

void fs_mem_ext4_record(void) {
    record_drop();
    if (!mounted_now) {
        fprintf(stderr, "fs_mem_ext4: a record starts on a mounted card\n");
        exit(1);
    }
    if (fs_ext4_backend.sync_all(false) != FS_OK) {
        fprintf(stderr, "fs_mem_ext4: the sync before the record failed\n");
        exit(1);
    }
    if (!ramdisk_mark(&rd))
        exit(1);
    rd.on_write = on_write;
    recording = true;
    record_held = true;
}

unsigned fs_mem_ext4_recorded(void) {
    return (unsigned)record_n;
}

// The bytes of the files under `dir`, as the ledger counts them.
static uint64_t bytes_under(const char *dir) {
    static char path[1100];
    uint64_t sum = 0;
    ext4_dir d;
    if (ext4_dir_open(&d, dir) != EOK)
        return 0;
    size_t dlen = strlen(dir);
    const ext4_direntry *e;
    while ((e = ext4_dir_entry_next(&d)) != NULL) {
        if (e->name_length + dlen + 2 > sizeof path ||
            (e->name_length == 1 && e->name[0] == '.') ||
            (e->name_length == 2 && e->name[0] == '.' && e->name[1] == '.'))
            continue;
        uint64_t at = d.next_off;
        snprintf(path, sizeof path, "%s%s%.*s", dir, dlen > 1 ? "/" : "", (int)e->name_length,
                 (const char *)e->name);
        if (e->inode_type == EXT4_DE_DIR) {
            char *sub = strdup(path);
            ext4_dir_close(&d);                 // one directory open at a time
            sum += bytes_under(sub);
            free(sub);
            if (ext4_dir_open(&d, dir) != EOK)
                return sum;
            d.next_off = at;
        } else if (e->inode_type == EXT4_DE_REG_FILE) {
            fs_stat_t st;
            if (fs_ext4_backend.stat(NULL, path, &st) == FS_OK)
                sum += st.size;
        }
    }
    ext4_dir_close(&d);
    return sum;
}

void fs_mem_ext4_cut(unsigned k) {
    if (!record_held || k > record_n) {
        fprintf(stderr, "fs_mem_ext4: a cut after write %u of %u recorded\n", k,
                (unsigned)record_n);
        exit(1);
    }
    recording = false;
    // What the unmount writes lands on an image about to be replaced: nothing of it is kept.
    fs_ext4_backend.unmount();
    // The image as the record began, then the first k writes again: each lands in a piece the
    // device wrote since the reset, with bytes it held since, as ramdisk_keep() allows.
    ramdisk_to_mark(&rd);
    for (unsigned i = 0; i < k; i++)
        memcpy(rd.image + record[i].sector * 512, record[i].data, record[i].count * 512u);
    mount_or_die();
    dirs_now = files_now = write_opens = 0;
    memset(writers, 0, sizeof writers);
    memset(fail_at, 0, sizeof fail_at);
    memset(fail_on, 0, sizeof fail_on);
    faked_n = 0;
    used_bytes = bytes_under("/");
}

uint64_t fs_mem_ext4_blocks(const char *path) {
    uint32_t ino = 0;
    struct ext4_inode inode;
    struct ext4_sblock *sb = NULL;
    if (fs_ext4_backend.sync_all(false) != FS_OK || ext4_raw_inode_fill(path, &ino, &inode) != EOK ||
        ext4_get_sblock("/", &sb) != EOK) {
        fprintf(stderr, "fs_mem_ext4: %s's blocks can't be read\n", path);
        exit(1);
    }
    return ext4_inode_get_blocks_count(sb, &inode) * 512u;
}

unsigned fs_mem_ext4_removing(void) {
    ext4_dir d;
    unsigned n = 0;
    if (fs_ext4_backend.sync_all(false) != FS_OK)
        goto fail;
    int r = ext4_dir_open(&d, "/.removing");
    if (r == ENOENT)
        return 0;
    if (r != EOK)
        goto fail;
    for (const ext4_direntry *e; (e = ext4_dir_entry_next(&d)) != NULL;)
        if (!(e->name_length == 1 && e->name[0] == '.') &&
            !(e->name_length == 2 && e->name[0] == '.' && e->name[1] == '.'))
            n++;
    ext4_dir_close(&d);
    return n;
fail:
    fprintf(stderr, "fs_mem_ext4: the removal directory can't be read\n");
    exit(1);
}

uint64_t fs_mem_ext4_free_bytes(void) {
    uint64_t total = 0, free_bytes = 0;
    if (fs_ext4_backend.sync_all(false) != FS_OK || fs_ext4_backend.space(&total, &free_bytes) != FS_OK) {
        fprintf(stderr, "fs_mem_ext4: the free space can't be read\n");
        exit(1);
    }
    return free_bytes;
}

bool fs_mem_ext4_sound(void) {
    int status = check_image();                 // unmounts first
    mount_or_die();
    dirs_now = files_now = write_opens = 0;
    memset(writers, 0, sizeof writers);
    return status == 0;
}

// The reads of the RAM disk so far (test_files: what a listing costs).
uint64_t fs_mem_ext4_reads(void) {
    return rd.reads;
}

void fs_mem_reset(void) {
    record_drop();
    if (!started)
        start();
    else if (check_image() != 0)
        damaged();
    ramdisk_put_back(&rd);
    clock_now = (fs_time_t){ 0 };
    mount_or_die();
    used_bytes = 0;
    faked_n = 0;
    memset(calls, 0, sizeof calls);
    memset(fail_at, 0, sizeof fail_at);
    memset(fail_on, 0, sizeof fail_on);
    read_max = 0;
    watch = NULL;
    dirs_now = dirs_most = files_now = write_opens = 0;
    memset(writers, 0, sizeof writers);
    capacity = FS_MEM_CAPACITY;
    last_event = -1;
}

void fs_mem_fail(fs_mem_op_t op, unsigned nth, fs_err_t err) {
    fail_at[op] = nth ? calls[op] + nth : 0;
    fail_on[op] = false;
    fail_err[op] = err;
}

void fs_mem_fail_from(fs_mem_op_t op, unsigned nth, fs_err_t err) {
    fail_at[op] = nth ? calls[op] + nth : 0;
    fail_on[op] = nth != 0;
    fail_err[op] = err;
}

unsigned fs_mem_calls(fs_mem_op_t op) {
    return calls[op];
}

void fs_mem_read_max(size_t n) {
    read_max = n;
}

void fs_mem_watch(fs_mem_watch_fn *fn) {
    watch = fn;
}

unsigned fs_mem_dirs_open(unsigned *most) {
    if (most)
        *most = dirs_most;
    return dirs_now;
}

void fs_mem_set_capacity(uint64_t bytes) {
    capacity = bytes;
}

static fs_err_t make_dirs(const char *path) {
    char dir[1024];
    size_t len = strlen(path);
    if (len >= sizeof dir)
        return FS_NAMETOOLONG;
    for (size_t i = 1; i < len; i++) {
        if (path[i] != '/')
            continue;
        memcpy(dir, path, i);
        dir[i] = 0;
        if (ext4_inode_exist(dir, EXT4_DE_DIR) != EOK && ext4_dir_mk(dir) != EOK)
            return FS_IO;
    }
    return FS_OK;
}

static struct ext4_time clamped(fs_time_t t) {
    return t.sec < 0            ? (struct ext4_time){ 0 }
           : t.sec > 0x7FFFFFFF ? (struct ext4_time){ .sec = 0x7FFFFFFF }
                                : (struct ext4_time){ .sec = (uint32_t)t.sec, .nsec = t.nsec };
}

fs_err_t fs_mem_put(const char *path, const void *data, size_t n) {
    if (!path || path[0] != '/')
        return FS_INVAL;
    if (!mounted_now)
        return FS_NOCARD;
    if (ext4_inode_exist(path, EXT4_DE_DIR) == EOK)
        return FS_ISDIR;
    fs_err_t err = make_dirs(path);
    if (err != FS_OK)
        return err;
    uint64_t before = file_size(path);
    // As fs_mem's: the file emptied first, then FS_NOSPC if its new bytes don't fit.
    uint64_t others = used_bytes - (before < used_bytes ? before : used_bytes);
    bool fits = capacity >= others && n <= capacity - others;
    ext4_file f;
    if (ext4_fopen(&f, path, "wb") != EOK)
        return FS_IO;
    unfake(f.inode);
    size_t wc = 0;
    int r = n && fits ? ext4_fwrite(&f, data, n, &wc) : EOK;
    ext4_fclose(&f);
    ledger(before, wc);
    if (r != EOK || (fits && wc != n))
        return FS_IO;
    if (!fits)
        return FS_NOSPC;
    (void)ext4_mtime_set(path, clamped(clock_now));
    return FS_OK;
}

fs_err_t fs_mem_get(const char *path, void *buf, size_t cap, size_t *n) {
    *n = 0;
    if (!mounted_now)
        return FS_NOCARD;
    if (ext4_inode_exist(path, EXT4_DE_DIR) == EOK)
        return FS_ISDIR;
    ext4_file f;
    if (ext4_fopen(&f, path, "rb") != EOK)
        return FS_NOENT;
    size_t rc = 0;
    int r = cap ? ext4_fread(&f, buf, cap, &rc) : EOK;
    *n = (size_t)ext4_fsize(&f);
    ext4_fclose(&f);
    return r == EOK ? FS_OK : FS_IO;
}

// While unmounted, the card stays so: the next mount finds it.
void fs_mem_card_change(bool keep_files) {
    bool was = mounted_now;
    fs_ext4_backend.unmount();
    if (!keep_files) {
        ramdisk_put_back(&rd);
        used_bytes = 0;
        faked_n = 0;
    }
    if (was)
        mount_or_die();
    else
        mounted_now = false;
    dirs_now = files_now = 0;
    memset(writers, 0, sizeof writers);
}

void fs_mem_set_clock(fs_time_t t) {
    clock_now = t;
}

void fs_mem_set_time(int64_t t) {
    clock_now = fs_time_s(t);
}

unsigned fs_mem_open_files(void) {
    return files_now;
}

unsigned fs_mem_write_opens(void) {
    return write_opens;
}

// The inode's size, set outside the journal and written at once: blocks stay as they are.
fs_err_t fs_mem_set_size(const char *path, uint64_t size) {
    ext4_file f;
    if (ext4_fopen2(&f, path, O_RDONLY) != EOK)
        return FS_NOENT;
    uint32_t ino = f.inode;
    uint64_t bytes = ext4_fsize(&f);
    ext4_fclose(&f);
    int i = faked_at(ino);
    if (i >= 0)
        bytes = faked[i].bytes;
    if (size == 0) {                                // fs_mem's override cleared: the real size
        if (i < 0)
            return FS_OK;
        unfake(ino);
        size = bytes;
    }
    if (size < bytes)
        unsupported("fs_mem_set_size() below the file's bytes");
    struct ext4_inode_ref ref;
    if (ext4_fs_get_inode_ref(ext4_mount_fs("/"), ino, &ref) != EOK)
        return FS_IO;
    ext4_inode_set_size(ref.inode, size);
    ref.dirty = true;
    if (ext4_fs_put_inode_ref(&ref) != EOK || ext4_cache_flush("/") != EOK)
        return FS_IO;
    if (size > bytes && i < 0) {
        if (faked_n == FAKED)
            unsupported("more than 8 files fs_mem_set_size() grew");
        i = (int)faked_n++;
        faked[i].ino = ino;
        faked[i].bytes = bytes;
    }
    return FS_OK;
}

void fs_mem_refuse(const char *kind) {
    if (kind)
        unsupported("fs_mem_refuse()");
}

bool fs_mem_mounted(void) {
    return mounted_now;
}

int fs_mem_last_card_event(void) {
    return last_event;
}
