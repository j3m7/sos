// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/fs/fs_fat.c, the file layer's FatFs backend, where test_fs_layer.c's shared tests don't
// reach: FR_DENIED's causes asked again, names too long, a log reader revoked by a writer that
// isn't on the layer yet (FILES_ROTATED), the root and other directories named by themselves,
// a directory seek past its end, paths FatFs would read its own way, the card's space and a full
// card in clusters, no card, a close whose sync fails, and the open-file table's key.
//
// Over an exFAT RAM disk with FatFs wrapped as in the firmware, as test_fs_layer_fatfs: its
// hooks (fs_layer_fat_hooks.h) are used here too.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "fs/fat/fattime.h"
#include "fs/fat/logreaders.h"
#include "fs/fs.h"
#include "fs/fs_fat.h"
#include "fs/fs_fat_denied.h"
#include "fs/fs_vol.h"

#include "test.h"

#include "fs_layer_fat_hooks.h"

static void put(const char *path, const char *s) {
    CHECK_EQ(hook_put(path, s, strlen(s)), FS_OK);
}

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_USER, path, &st) == FS_OK;
}

// A small card, 8 MB of 4 KB clusters, mounted in place of the test disk until the next
// setup(): one that fills quickly.
static fsck_disk_t *small;

static void small_card(void) {
    fsck_disk_unmount();
    if (small)
        fsck_disk_free(small);
    small = fsck_disk_format_aligned(16384, FM_EXFAT, 1, 4096, 128);
    CHECK(small != NULL);
    if (!small || !fsck_disk_mount(small)) {
        fprintf(stderr, "test_fs_fat: the small disk doesn't mount\n");
        exit(1);
    }
    hook_generation++;
    fs_init(&fs_fat_backend);
}

// Writes zeros to `f` until the card is full: the last write comes up short.
static void fill(fs_file_t *f) {
    static const uint8_t zeros[65536];
    for (;;) {
        size_t n = 0;
        fs_err_t err = fs_write(f, zeros, sizeof zeros, &n);
        if (err != FS_OK) {
            CHECK_EQ(err, FS_NOSPC);
            CHECK(n < sizeof zeros);
            return;
        }
        CHECK_EQ(n, sizeof zeros);
    }
}

// --- FR_DENIED, asked again -----------------------------------------------------------------

TEST(denied_read_only) {
    setup();
    put("/ro", "x");
    CHECK_EQ(f_chmod("/ro", AM_RDO, AM_RDO), FR_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/ro", FS_O_WRITE), FS_ACCES);
    CHECK_EQ(fs_open(&f, &FS_USER, "/ro", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_ACCES);
    CHECK_EQ(fs_remove(&FS_USER, "/ro"), FS_ACCES);
    CHECK_EQ(fs_open(&f, &FS_USER, "/ro", FS_O_READ), FS_OK);         // reading is allowed
    CHECK_EQ(fs_close(&f), FS_OK);
}

TEST(denied_directory) {
    setup();
    put("/d/f", "x");
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/d", FS_O_WRITE | FS_O_CREATE), FS_ISDIR);
    CHECK_EQ(fs_open(&f, &FS_USER, "/d", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_ISDIR);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_NOTEMPTY);
}

// The card full: a short write, a seek that can't extend, and a directory that can't be made
// (f_mkdir()'s FR_DENIED: no cluster for it).
TEST(denied_card_full) {
    setup();
    small_card();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/big", FS_O_WRITE | FS_O_CREATE), FS_OK);
    fill(&f);
    uint64_t at = fs_tell(&f);
    CHECK_EQ(fs_seek(&f, at + 1000000), FS_NOSPC);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOSPC);
    CHECK(!exists("/d"));
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(free_bytes, 0);
    // Room again once the file goes.
    CHECK_EQ(fs_remove(&FS_USER, "/big"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
}

// files_error_at()'s words come from the same look (fs_fat_denied()).
TEST(denied_causes_shared) {
    setup();
    put("/d/f", "x");
    put("/ro", "x");
    CHECK_EQ(f_chmod("/ro", AM_RDO, AM_RDO), FR_OK);
    CHECK_EQ(fs_fat_denied(true, "/ro"), FS_FAT_DENIED_READONLY);
    CHECK_EQ(fs_fat_denied(true, "/d"), FS_FAT_DENIED_NOTEMPTY);
    CHECK_EQ(fs_fat_denied(true, "/gone"), FS_FAT_DENIED_UNKNOWN);
    CHECK_EQ(fs_fat_denied(false, "/d"), FS_FAT_DENIED_ISDIR);
    CHECK_EQ(fs_fat_denied(false, "/ro"), FS_FAT_DENIED_READONLY);
    CHECK_EQ(fs_fat_denied(false, "/new"), FS_FAT_DENIED_NOROOM);
    CHECK_EQ(fs_fat_denied(false, "/"), FS_FAT_DENIED_NOROOM);
}

// --- names ----------------------------------------------------------------------------------

TEST(names_too_long) {
    setup();
    char name[300], path[400];
    memset(name, 'n', 256);
    name[256] = 0;
    snprintf(path, sizeof path, "/%s", name);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_NAMETOOLONG);
    CHECK_EQ(fs_mkdir(&FS_USER, path), FS_NAMETOOLONG);
    snprintf(path, sizeof path, "/%s/f", name);                         // on the way
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_NAMETOOLONG);
    put("/f", "x");
    snprintf(path, sizeof path, "/%s", name);
    CHECK_EQ(fs_rename(&FS_USER, "/f", path, 0), FS_NAMETOOLONG);
    CHECK_EQ(fs_rename(&FS_USER, path, "/g", 0), FS_NAMETOOLONG);
    CHECK_EQ(fs_set_times(&FS_USER, path, 1600000000), FS_NAMETOOLONG);
    CHECK_EQ(fs_remove(&FS_USER, path), FS_NAMETOOLONG);
    // 255 characters fit; a bad character in a short name is FS_INVAL.
    name[255] = 0;
    snprintf(path, sizeof path, "/%s", name);
    CHECK_EQ(fs_mkdir(&FS_USER, path), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/a?b"), FS_INVAL);
    CHECK_EQ(fs_rename(&FS_USER, "/f", "/a|b", 0), FS_INVAL);
}

// Paths FatFs would read its own way: relative to its current directory, a ':' naming a drive
// (FR_INVALID_DRIVE, which would read as no card), a control character ending the path.
TEST(paths_fatfs_reads_otherwise) {
    setup();
    put("/f", "x");
    fs_stat_t st;
    fs_file_t f;
    CHECK_EQ(fs_stat(&FS_USER, "f", &st), FS_INVAL);
    CHECK_EQ(fs_stat(&FS_USER, "0:/f", &st), FS_INVAL);
    CHECK_EQ(fs_stat(&FS_USER, "/f:x", &st), FS_INVAL);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f\001x", FS_O_READ), FS_INVAL);
    // (the console's cred: path_is_protected() refuses FS_USER a path it can't read)
    CHECK_EQ(fs_open(&f, &FS_CONSOLE, "/g:x", FS_O_WRITE | FS_O_CREATE), FS_INVAL);
    CHECK_EQ(fs_rename(&FS_CONSOLE, "/f", "/a:b", 0), FS_INVAL);
    CHECK_EQ(fs_stat(&FS_USER, "\\f", &st), FS_OK);                   // FatFs's other separator
}

// --- the log's readers ----------------------------------------------------------------------

// A writer not on the layer yet (phase 2) rotates a log file under a reader on the layer:
// logreaders.c's wraps revoke the reader, and its read says FILES_ROTATED, which is FS_REVOKED.
TEST(rotated_by_a_caller_off_the_layer) {
    setup();
    put("/sys/log/sos.log", "old\n");
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/sys/log/sos.log", FS_O_READ), FS_OK);
    CHECK_EQ(f_rename("/sys/log/sos.log", "/sys/log/sos.log.1"), FR_OK);
    char buf[8];
    size_t n = 9;
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_REVOKED);
    CHECK_EQ(n, 0);
    CHECK_EQ(fs_seek(&r, 0), FS_REVOKED);
    CHECK_EQ(fs_gets(&r, buf, sizeof buf, &n), FS_REVOKED);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(logreaders_count(), 0);
}

// An append without create opens what is there, at its end, and makes nothing; its readers read
// on (the wrap tells an append by FA_OPEN_APPEND).
TEST(append_without_create) {
    setup();
    put("/sys/log/x", "ab");
    fs_file_t f, r;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/new", FS_O_WRITE | FS_O_APPEND), FS_NOENT);
    CHECK(!exists("/sys/log/new"));
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/log/dir"), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/dir", FS_O_WRITE | FS_O_APPEND), FS_NOENT);
    CHECK_EQ(fs_open(&r, &FS_USER, "/sys/log/x", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/x", FS_O_WRITE | FS_O_APPEND), FS_OK);
    CHECK_EQ(fs_tell(&f), 2);
    char buf[4];
    size_t n;
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 2);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
}

// --- directories ----------------------------------------------------------------------------

TEST(directories_named_by_themselves) {
    setup();
    put("/d/f", "x");
    static const char *const paths[] = { "/", "//", "/.", "/d/..", "/d/.", "\\" };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        fs_stat_t st;
        memset(&st, 0x55, sizeof st);
        CHECK_EQ(fs_stat(&FS_USER, paths[i], &st), FS_OK);
        CHECK_EQ(st.kind, FS_KIND_DIR);
        CHECK_EQ(st.mode, 0755);
        CHECK_EQ(st.name[0], 0);
        CHECK_EQ(st.size, 0);
        CHECK_EQ(st.mtime, 0);
    }
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/x/..", &st), FS_NOPATH);
    CHECK_EQ(fs_stat(&FS_USER, "/d/f/..", &st), FS_NOPATH);
    CHECK_EQ(fs_stat(&FS_USER, "/a*b", &st), FS_INVAL);
}

static int count_rest(fs_dir_t *d) {
    fs_stat_t st;
    int n = 0;
    while (fs_readdir(d, &st) == FS_OK && st.name[0])
        n++;
    return n;
}

// A place past the directory's end reads as the end, wherever it falls; 0 is the start again.
TEST(dir_seek_past_end) {
    setup();
    put("/d/a", "");
    put("/d/b", "");
    fs_dir_t d;
    fs_stat_t st;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    uint64_t size = fs_dir_size(&d);
    CHECK(size >= 4096);                                    // a cluster
    static const uint64_t places[] = { 2048, 4096, 1u << 20, 1ull << 33 };
    for (size_t i = 0; i < sizeof places / sizeof places[0]; i++) {
        CHECK_EQ(fs_dir_seek(&d, places[i]), FS_OK);
        CHECK_EQ(fs_readdir(&d, &st), FS_OK);
        CHECK_EQ(st.name[0], 0);
        if (places[i] >= size)
            CHECK_EQ(fs_dir_tell(&d), places[i]);
        CHECK_EQ(fs_dir_seek(&d, 0), FS_OK);
        CHECK_EQ(count_rest(&d), 2);
    }
    CHECK_EQ(fs_dir_seek(&d, 33), FS_INVAL);                // not an entry's place
    CHECK_EQ(fs_closedir(&d), FS_OK);
}

// fs_dir_id() is the first cluster f_opendir() reads (lua_held.c's identity before the layer),
// 0 for the root, and stays when the directory grows past its first cluster.
TEST(dir_id_first_cluster) {
    setup();
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    DIR raw;
    CHECK_EQ(f_opendir(&raw, "/d"), FR_OK);
    uint32_t sclust = (uint32_t)raw.obj.sclust;
    f_closedir(&raw);
    CHECK(sclust >= 2);
    fs_dir_t d;
    fs_id_t id;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &id), FS_OK);
    CHECK_EQ(id.ino, sclust);
    CHECK_EQ(id.gen, 0);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    for (int i = 0; i < 60; i++) {                          // 128 B each: past a 4 KB cluster
        char p[64];
        snprintf(p, sizeof p, "/d/a-long-enough-name-%02d", i);
        CHECK_EQ(hook_put(p, "x", 1), FS_OK);
    }
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    CHECK(fs_dir_size(&d) > (uint64_t)fsck_disk_fs()->csize * 512);    // past its first cluster
    CHECK_EQ(fs_dir_id(&d, &id), FS_OK);
    CHECK_EQ(id.ino, sclust);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &id), FS_OK);
    CHECK_EQ(id.ino, 0);
    CHECK_EQ(fs_closedir(&d), FS_OK);
}

// What walk_dir_size() gives: the root's size isn't kept.
TEST(dir_size_root) {
    setup();
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    CHECK_EQ(fs_dir_size(&d), 0);
    CHECK_EQ(fs_closedir(&d), FS_OK);
}

// --- space, times, the card -----------------------------------------------------------------

// test_fs_layer.c's `space` in clusters: a byte takes one.
TEST(space_in_clusters) {
    setup();
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    FATFS *fs = fsck_disk_fs();
    uint64_t cluster = (uint64_t)fs->csize * 512;
    CHECK_EQ(total, (uint64_t)(fs->n_fatent - 2) * cluster);
    CHECK(free_bytes < total && free_bytes >= total - 8 * cluster); // the bitmap, up-case, root
    uint64_t before = free_bytes;
    put("/f", "12345");
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(free_bytes, before - cluster);
}

TEST(times_convert) {
    setup();
    put("/f", "x");
    fs_stat_t st;
    static const int64_t times[] = { 315532800, 1700000000, 1700000001, 4354819198 };
    for (size_t i = 0; i < sizeof times / sizeof times[0]; i++) {
        CHECK_EQ(fs_set_times(&FS_USER, "/f", times[i]), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
        CHECK_EQ(st.mtime, times[i] & ~(int64_t)1);
    }
    CHECK_EQ(fs_set_times(&FS_USER, "/f", 315532799), FS_INVAL);
    CHECK_EQ(fs_set_times(&FS_USER, "/f", 4354819200), FS_INVAL);
    // A file opened to write and closed with a time, not written: dated all the same.
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close_at(&f, 1500000000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1500000000);
    CHECK_EQ(fattime_pinned(), 0);                          // pinned during the close alone
    // A date FAT can't hold: a plain close.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close_at(&f, 1000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1500000000);
}

TEST(no_card) {
    setup();
    put("/f", "x");
    fsck_disk_unmount();                    // f_mount(NULL): FatFs's volume unregistered
    fs_stat_t st;
    fs_file_t f;
    fs_dir_t d;
    uint64_t total, free_bytes;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_NOCARD);
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_NOCARD);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_NOCARD);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOCARD);
    CHECK_EQ(fs_space(&total, &free_bytes), FS_NOCARD);
    hook_mount();
}

// The card unmounted under an open handle, and not mounted again yet: FatFs finds the handle's
// volume gone (FR_INVALID_OBJECT).
TEST(unmounted_under_a_handle) {
    setup();
    put("/f", "x");
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    fsck_disk_unmount();
    char buf[4];
    size_t n;
    CHECK_EQ(fs_read(&f, buf, 1, &n), FS_STALE);
    hook_mount();
    CHECK_EQ(fs_close(&f), FS_STALE);       // a new card id: the layer's own answer
}

// A close whose sync fails says so, and lets go of the file all the same (fclose_wrap.c).
TEST(close_sync_fails) {
    setup();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    fsck_disk_sync_fails = true;
    CHECK_EQ(fs_close(&f), FS_IO);
    fsck_disk_sync_fails = false;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// --- the key --------------------------------------------------------------------------------

// The same key from an open and from the path, however the path is spelled; another file's
// differs; a file open to write can't be looked up (FatFs's lock).
TEST(keys) {
    setup();
    put("/sys/log/a", "1");
    put("/sys/log/b", "2");
    fs_file_store_t s;
    fs_key_t k_open, k_path, k_other;
    CHECK_EQ(fs_fat_backend.open(&s, "/SYS/log/A.", FS_O_READ, &k_open), FS_OK);
    CHECK_EQ(fs_fat_backend.key_of("/sys//log/./a", &k_path), FS_OK);
    CHECK_EQ(k_open.hi, k_path.hi);
    CHECK_EQ(k_open.lo, k_path.lo);
    CHECK_EQ(fs_fat_backend.key_of("/sys/log/b", &k_other), FS_OK);
    CHECK(k_other.hi != k_open.hi || k_other.lo != k_open.lo);
    CHECK_EQ(fs_fat_backend.close(&s, NULL), FS_OK);
    CHECK_EQ(fs_fat_backend.key_of("/sys/log/c", &k_other), FS_NOENT);
    CHECK_EQ(fs_fat_backend.key_of("/sys/log", &k_other), FS_NOENT);    // a directory
    CHECK_EQ(fs_fat_backend.key_of("/nodir/c", &k_other), FS_NOPATH);
    CHECK_EQ(fs_fat_backend.open(&s, "/sys/log/a", FS_O_WRITE, &k_open), FS_OK);
    CHECK_EQ(fs_fat_backend.key_of("/sys/log/a", &k_path), FS_BUSY);
    CHECK_EQ(fs_fat_backend.close(&s, NULL), FS_OK);
}

// fs_name_fold() over FatFs (decision 28): FatFs's own fold, ff_wtoupper(), for every code point
// in the Basic Multilingual Plane, and a code point above it unchanged, as exFAT compares names.
TEST(name_fold) {
    setup();
    CHECK(fs_fat_backend.name_fold == fs_fat_name_fold);
    fs_init(&fs_fat_backend);
    CHECK_EQ(fs_name_fold('a'), 'A');                               // ASCII
    CHECK_EQ(fs_name_fold('A'), 'A');
    CHECK_EQ(fs_name_fold('5'), '5');
    CHECK_EQ(fs_name_fold(0xe4), 0xc4);                             // Latin-1: ä to Ä
    CHECK_EQ(fs_name_fold(0xff), 0x178);                            // ÿ to Ÿ, out of Latin-1
    CHECK_EQ(fs_name_fold(0xf7), 0xf7);                             // ÷ has no case
    CHECK_EQ(fs_name_fold(0x3c3), 0x3a3);                           // BMP: Greek σ to Σ
    CHECK_EQ(fs_name_fold(0x43e), 0x41e);                           // Cyrillic о to О
    CHECK_EQ(fs_name_fold(0xff41), 0xff21);                         // full-width ａ to Ａ
    CHECK_EQ(fs_name_fold(0x10428), 0x10428);                       // above U+FFFF: as it is
    CHECK_EQ(fs_name_fold(0x10400), 0x10400);
    CHECK_EQ(fs_name_fold(0x10ffff), 0x10ffff);
    unsigned differ = 0, folded = 0;
    for (uint32_t c = 0; c <= 0xffff; c++) {
        uint32_t want = (uint32_t)ff_wtoupper((DWORD)c);
        if (fs_name_fold(c) != want && differ++ < 5)
            printf("  U+%04X: fs_name_fold U+%04X, ff_wtoupper U+%04X\n", (unsigned)c,
                   (unsigned)fs_name_fold(c), (unsigned)want);
        folded += want != c;
    }
    CHECK_EQ(differ, 0);
    CHECK(folded > 800);
    // And the card agrees: a name made in one case is found in the other.
    put("/\xc3\xa4rger", "x");                                     // ärger
    CHECK(exists("/\xc3\x84RGER"));
}

// --- the volume (src/fs/fs_fat_vol.c) -------------------------------------------------------

// The backend's own FATFS on drive 0, in place of the hooks' (fsck_disk's): unmounted, mounted
// again, its kind and space as `sd info` gives them.
TEST(volume_mount_unmount) {
    setup();
    put("/f", "x");
    FATFS *theirs = fsck_disk_fs();
    uint32_t unit = (uint32_t)theirs->csize * 512;
    uint64_t total = (uint64_t)(theirs->n_fatent - 2) * unit;
    fs_unmount();
    fs_stat_t st;
    fs_volume_t v;
    fs_why_t why = { 0 };
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_NOCARD);
    CHECK_EQ(fs_volume(&v, 0, &why), FS_NOCARD);
    CHECK_EQ(why.code, FR_NOT_ENABLED);
    CHECK(why.words != NULL);
    const char *kind = NULL, *refusal = NULL;
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    CHECK(strcmp(kind, "exFAT") == 0);
    CHECK(strcmp(refusal, "") == 0);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(fs_volume(&v, 0, &why), FS_OK);
    CHECK(strcmp(v.kind, "exFAT") == 0);
    CHECK_EQ(v.unit, unit);
    CHECK_EQ(v.total, total);
    CHECK_EQ(v.free_bytes, 0);              // not asked
    CHECK_EQ(fs_volume(&v, FS_VOLUME_FREE, &why), FS_OK);
    CHECK(v.free_bytes > 0 && v.free_bytes < v.total);
    uint64_t space_total, space_free;
    CHECK_EQ(fs_space(&space_total, &space_free), FS_OK);   // the same count by both
    CHECK_EQ(space_total, v.total);
    CHECK_EQ(space_free, v.free_bytes);
    fs_unmount();
    hook_mount();
}

// A FAT32 card: refused and let go (no later path call reaches it); no volume at all: failed,
// with FatFs's result.
TEST(volume_refused_and_failed) {
    setup();
    fsck_disk_unmount();
    fsck_disk_t *fat32 = fsck_disk_fat32(1);
    CHECK(fat32 != NULL);
    fsck_disk_attach(fat32);
    fs_why_t why = { 0 };
    const char *kind = NULL, *refusal = NULL;
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_REFUSED);
    CHECK(strcmp(refusal, "FAT32") == 0);
    CHECK(strcmp(kind, "") == 0);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);
    fsck_disk_attach(NULL);
    fsck_disk_free(fat32);
    fsck_disk_t *blank = fsck_disk_new(FSCK_DISK_SMALL_SECTORS);
    CHECK(blank != NULL);
    fsck_disk_attach(blank);
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_FAILED);
    CHECK_EQ(why.code, FR_NO_FILESYSTEM);
    CHECK(why.words != NULL);
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);
    // Formatted: exFAT, and it mounts.
    static uint8_t work[FS_FAT_FORMAT_WORK];
    CHECK_EQ(fs_format_work(), sizeof work);
    CHECK(strcmp(fs_format_kind(), "exFAT") == 0);
    CHECK_EQ(fs_format(work, sizeof work, &why), FS_OK);
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    CHECK(strcmp(kind, "exFAT") == 0);
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    fs_unmount();
    fsck_disk_attach(NULL);
    fsck_disk_free(blank);
    fsck_disk_attach(hook_disk);
    hook_mount();
}

TEST_MAIN(
    RUN(denied_read_only);
    RUN(denied_directory);
    RUN(denied_card_full);
    RUN(denied_causes_shared);
    RUN(names_too_long);
    RUN(paths_fatfs_reads_otherwise);
    RUN(rotated_by_a_caller_off_the_layer);
    RUN(append_without_create);
    RUN(directories_named_by_themselves);
    RUN(dir_seek_past_end);
    RUN(dir_id_first_cluster);
    RUN(dir_size_root);
    RUN(space_in_clusters);
    RUN(times_convert);
    RUN(no_card);
    RUN(unmounted_under_a_handle);
    RUN(close_sync_fails);
    RUN(keys);
    RUN(name_fold);
    RUN(volume_mount_unmount);
    RUN(volume_refused_and_failed);
)
