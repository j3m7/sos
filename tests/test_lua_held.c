// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_held.c: a file read in chunks is opened once and read in order; a
// directory listed in pages is opened once and every entry comes once; a card change refuses the
// next chunk; the held file can't be replaced meanwhile (FS_BUSY); after release nothing is held
// (#517). Files and directories are read through the file layer, as in the firmware, and the
// tests change the card through it too. Built three ways: over the layer's card in memory
// (src/fs/fs_mem.c), over ext4 (its twin), and with LUA_TEST_FATFS over the FatFs backend
// (src/fs/fs_fat.c) on an exFAT image, where the tests of FatFs's directory layout (contiguous
// directories, slots, damage, the seek to a place, #1036) also run and look at the card with
// FatFs itself.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/fs.h"
#ifdef LUA_TEST_FATFS
#include "ff.h"
#include "fs/fat/dirtable_ff.h"
#include "fs/fat/ffx.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "fs/fs_fat_int.h"
#else
#include "fs/fs_mem.h"
#endif
#include "layer_files.h"
#include "lua/lua_held.h"
#include "test.h"

#define CHUNK 4096

static lua_held_t h;

// 2026-12-28 and 2026-12-29, 00:00 UTC: a day after the files were made, and the next.
#define DAY_LATER  1798416000
#define DAY_LATER2 1798502400

#ifdef LUA_TEST_FATFS
// A mount, as the firmware's: a new card to the file layer, which lua_held.c's reads go
// through, so a handle a test leaves open is forgotten (the card's generation stays the same).
static bool mount(fsck_disk_t *d) {
    if (!fsck_disk_mount(d))
        return false;
    fs_init(&fs_fat_backend);
    return true;
}

static fsck_disk_t *card_disk;
#endif

// An empty card, mounted, the layer on it; card_end() lets it go.
static void card_new(void) {
#ifdef LUA_TEST_FATFS
    card_disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(card_disk && mount(card_disk));
#else
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_mem_set_time(1798329600);        // 2026-12-27 00:00 UTC: files made now have a time
    fs_init(fs_mem_own_lock(false));
#endif
}

static void card_end(void) {
#ifdef LUA_TEST_FATFS
    fsck_disk_unmount();
    fsck_disk_free(card_disk);
    card_disk = NULL;
#endif
}

// The file at `path` opened to write (append: at its end), `n` bytes of `data` written at `at`
// (unless append), cut there if `cut`, closed with `mtime` as its time.
static void change(const char *path, bool append, uint64_t at, const char *data, size_t n,
                   bool cut, int64_t mtime) {
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_WRITE | (append ? FS_O_APPEND : 0u)), FS_OK);
    if (!append)
        CHECK_EQ(fs_seek(&f, at), FS_OK);
    size_t put = 0;
    if (n)
        CHECK_EQ(fs_write(&f, data, n, &put), FS_OK);
    if (cut)
        CHECK_EQ(fs_truncate(&f), FS_OK);
    CHECK_EQ(fs_close_at(&f, mtime), FS_OK);
}

#ifdef LUA_TEST_FATFS
// FatFs's own DIR of `path`, opened and closed beside lua_held.c's (whose DIR is inside the file
// layer's handle): its first cluster, size and contiguity, as the held one read them.
static DIR raw_dir(const char *path) {
    DIR d;
    memset(&d, 0, sizeof(d));
    CHECK_EQ(f_opendir(&d, path), FR_OK);
    f_closedir(&d);
    return d;
}
#endif

// sos.read's loop (lua_core1.c read_file): chunks from 0 until one comes back empty.
static size_t read_all(const char *path, uint32_t card, uint8_t *out, size_t cap, int *fr) {
    size_t total = 0;
    uint8_t buf[CHUNK];
    for (;;) {
        size_t got = 0;
        *fr = lua_held_read(&h, path, total, card, 0, buf, CHUNK, &got);
        if (*fr != FS_OK || got == 0)
            return total;
        CHECK(total + got <= cap);
        memcpy(out + total, buf, got);
        total += got;
    }
}

TEST(a_file_is_opened_once_and_read_whole) {
    card_new();
    CHECK(layer_put_file("/big.bin", 100000, 7, 0));   // 25 chunks
    memset(&h, 0, sizeof(h));
    static uint8_t out[100000];
    int fr;
    CHECK_EQ(read_all("/big.bin", 1, out, sizeof(out), &fr), (size_t)100000);
    CHECK_EQ(fr, FS_OK);
    CHECK_EQ(h.opens, 1u);
    for (uint32_t i = 0; i < 100000; i += 997)
        CHECK_EQ(out[i], layer_pattern("/big.bin", 7, i));
    CHECK(!h.open);                                     // the end let go of the file
    // Read again from the start: opened again (the end closed it).
    CHECK_EQ(read_all("/big.bin", 1, out, sizeof(out), &fr), (size_t)100000);
    CHECK_EQ(h.opens, 2u);
    // An offset that jumps: a seek, not a reopen.
    size_t got;
    uint8_t buf[CHUNK];
    CHECK_EQ(lua_held_read(&h, "/big.bin", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(lua_held_read(&h, "/big.bin", 50000, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);
    CHECK_EQ(buf[0], layer_pattern("/big.bin", 7, 50000));
    CHECK_EQ(h.opens, 3u);
    lua_held_release(&h);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    card_end();
}

TEST(a_held_file_cant_be_replaced_and_a_card_change_refuses) {
    card_new();
    CHECK(layer_put_file("/m.lua", 20000, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    uint8_t buf[CHUNK];
    CHECK_EQ(lua_held_read(&h, "/m.lua", 0, 5, 0, buf, CHUNK, &got), FS_OK);
    CHECK(h.open);
    // Another shell's rm or a download's replace, mid-read: refused, not spliced.
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/m.lua"), FS_BUSY);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/m.lua", "/n.lua", 0), FS_BUSY);
    // The card changed (another generation): the next chunk is refused and nothing stays held.
    CHECK_EQ(lua_held_read(&h, "/m.lua", CHUNK, 6, 0, buf, CHUNK, &got), LUA_HELD_CARD_CHANGED);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/m.lua"), FS_OK);                // released: the lock is gone
    // A missing file: its error, nothing held.
    CHECK_EQ(lua_held_read(&h, "/m.lua", 0, 6, 0, buf, CHUNK, &got), FS_NOENT);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    card_end();
}

// sos.list's loop (lua_core1.c l_list): pages from the running count until one is empty.
TEST(a_directory_is_opened_once_and_each_entry_comes_once) {
    card_new();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    enum { N = 600 };                                   // long names: several pages
    for (int i = 0; i < N; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/d/a-rather-long-file-name-%04d.txt", i);
        CHECK(layer_put_file(p, 10, (uint32_t)i, 0));
    }
    memset(&h, 0, sizeof(h));
    static bool seen[N];
    memset(seen, 0, sizeof(seen));
    uint8_t buf[CHUNK];
    uint64_t resume = 0;
    uint32_t n = 0, pages = 0, id = 0;
    uint64_t after_first = 0;
    for (;;) {
        uint32_t used;
        int64_t count;
        CHECK_EQ(lua_held_list(&h, "/d", &resume, &id, 1, 0, buf, CHUNK, &used, &count), FS_OK);
        if (!count)
            break;
        if (!pages)
            after_first = resume;           // a place the backend gave (FatFs: a byte offset)
        pages++;
        const uint8_t *p = buf;
        for (int64_t i = 0; i < count; i++) {
            int k = -1;
            CHECK_EQ(sscanf((const char *)p + 5, "a-rather-long-file-name-%d.txt", &k), 1);
            CHECK(k >= 0 && k < N && !seen[k]);
            seen[k] = true;
            p += 5 + strlen((const char *)p + 5) + 1;
        }
        n += (uint32_t)count;
    }
    CHECK_EQ(n, (uint32_t)N);
    CHECK(pages > 1);
    CHECK_EQ(h.opens, 1u);
    CHECK(!h.open);
    // A page asked from another place (an earlier one) opens the directory again.
    uint32_t used, no_id = 0;
    uint64_t early = after_first;
    int64_t count;
    CHECK_EQ(lua_held_list(&h, "/d", &early, &no_id, 1, 0, buf, CHUNK, &used, &count), FS_OK);
    CHECK(count > 0);
    CHECK_EQ(h.opens, 2u);
    // Another request (a read) lets go of the directory.
    size_t got;
    CHECK(layer_put_file("/f", 10, 1, 0));
    CHECK_EQ(lua_held_read(&h, "/f", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK(h.kind == LUA_HELD_FILE);
    lua_held_release(&h);
    card_end();
}

// A script that reads a chunk and then waits doesn't keep the file locked: after
// LUA_HELD_IDLE_US the handle is closed, the file can go, and the next chunk opens it again at
// the right place (or says it's gone).
TEST(an_idle_handle_is_closed_and_reopened_at_its_place) {
    card_new();
    CHECK(layer_put_file("/w.bin", 20000, 9, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read(&h, "/w.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    lua_held_idle(&h, t + LUA_HELD_IDLE_US - 1);
    CHECK(h.open);                                      // not yet
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/w.bin", "/x.bin", 0), FS_BUSY);
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK(!h.open);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/w.bin", "/x.bin", 0), FS_OK);     // no longer locked
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/x.bin", "/w.bin", 0), FS_OK);
    t += 5000000;
    CHECK_EQ(lua_held_read(&h, "/w.bin", CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);                         // not taken for the end
    CHECK_EQ(buf[0], layer_pattern("/w.bin", 9, CHUNK));
    CHECK_EQ(h.opens, 2u);
    // Idle again, and the file removed meanwhile: the next chunk says so.
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/w.bin"), FS_OK);
    CHECK_EQ(lua_held_read(&h, "/w.bin", 2 * CHUNK, 1, t + 3000000, buf, CHUNK, &got),
             FS_NOENT);
    CHECK(h.kind == LUA_HELD_NONE);
    // A directory listed in pages, idle between them: every entry still comes once.
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/e"), FS_OK);
    enum { N = 300 };
    for (int i = 0; i < N; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/e/another-long-entry-name-%04d.dat", i);
        CHECK(layer_put_file(p, 1, (uint32_t)i, 0));
    }
    static bool seen[N];
    memset(seen, 0, sizeof(seen));
    uint64_t resume = 0;
    uint32_t n = 0, id = 0;
    for (;;) {
        uint32_t used;
        int64_t count;
        t += 3000000;
        CHECK_EQ(lua_held_list(&h, "/e", &resume, &id, 1, t, buf, CHUNK, &used, &count), FS_OK);
        lua_held_idle(&h, t + LUA_HELD_IDLE_US);        // closed between every two pages
        if (!count)
            break;
        const uint8_t *p = buf;
        for (int64_t i = 0; i < count; i++) {
            int k = -1;
            CHECK_EQ(sscanf((const char *)p + 5, "another-long-entry-name-%d.dat", &k), 1);
            CHECK(k >= 0 && k < N && !seen[k]);
            seen[k] = true;
            p += 5 + strlen((const char *)p + 5) + 1;
        }
        n += (uint32_t)count;
    }
    CHECK_EQ(n, (uint32_t)N);
    lua_held_release(&h);
    card_end();
}

// sos.lines (#698): chunks with script code between them, the file closed (idle) and opened
// again by name each time. The previous chunk's mark refuses a replaced file and a cut one (no
// splice); an appended one is read on.
TEST(identity_refuses_a_replaced_or_cut_file) {
    card_new();
    CHECK(layer_put_file("/l.txt", 20000, 3, 0));
    CHECK(layer_put_file("/other", 20000, 4, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    lua_file_mark_t id, id2;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK(id.ino >= 2);
    CHECK_EQ(id.size, 20000u);
    CHECK(id.mtime != 0);
    // Another request between chunks (a read of another file), then the same file: read on.
    CHECK_EQ(lua_held_read(&h, "/other", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK(!memcmp(&id2, &id, sizeof(id)));
    CHECK_EQ(buf[0], layer_pattern("/l.txt", 3, CHUNK));
    // Appended to while closed, a day later: read on, the new bytes included (it grew, so its
    // new time is an append's), and the next chunk carries the new mark.
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    change("/l.txt", true, 0, "tail", 4, false, DAY_LATER);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 20000, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(got, 4u);
    CHECK(!memcmp(buf, "tail", 4));
    CHECK_EQ(id2.ino, id.ino);
    CHECK_EQ(id2.size, 20004u);
    CHECK(id2.mtime != id.mtime);
    // Replaced (another file renamed over it) while closed: refused, nothing read.
    lua_held_release(&h);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/l.txt"), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/other", "/l.txt", 0), FS_OK);
    got = 99;
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 2 * CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK_EQ(got, 0u);
    CHECK(h.kind == LUA_HELD_NONE);                    // nothing held after
    // Cut, below the place reached or not: refused, whatever the time (no append shrinks it).
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    lua_held_release(&h);
    change("/l.txt", false, 5000, NULL, 0, true, DAY_LATER);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 2 * CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 5000, 1, t, &id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    // Without a mark to check (sos.read, require), as before: no refusal.
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(id2.ino, id.ino);
    lua_held_release(&h);
    card_end();
}

// #1270: a rewrite in place keeps the identity (over ext4 always; over FatFs when the bytes are
// written over without a truncate, as here): the same size with another time is refused. And
// the generation is compared with the inode.
TEST(a_file_rewritten_in_place_is_refused) {
    card_new();
    CHECK(layer_put_file("/r.txt", 3 * CHUNK, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    lua_file_mark_t id, id2;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read_id(&h, "/r.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    // Unchanged across an idle close: read on, the same mark.
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK(!h.open);
    CHECK_EQ(lua_held_read_id(&h, "/r.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);
    CHECK(!memcmp(&id2, &id, sizeof(id)));
    // Another generation (an ext4 inode freed and used again): refused.
    lua_file_mark_t other = id;
    other.gen++;
    CHECK_EQ(lua_held_read_id(&h, "/r.txt", 2 * CHUNK, 1, t, &other, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK(h.kind == LUA_HELD_NONE);
    // Written over in place a day later, the same size: the identity stays, the time moved.
    CHECK_EQ(lua_held_read_id(&h, "/r.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    lua_held_release(&h);
    change("/r.txt", false, 0, "new!", 4, false, DAY_LATER);
    got = 99;
    CHECK_EQ(lua_held_read_id(&h, "/r.txt", 2 * CHUNK, 1, t, &id2, buf, CHUNK, &got, &id),
             LUA_HELD_FILE_CHANGED);
    CHECK_EQ(got, 0u);
    CHECK(h.kind == LUA_HELD_NONE);
    // Read again from the start, it is the file as it is now.
    CHECK_EQ(lua_held_read_id(&h, "/r.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK_EQ(id.ino, id2.ino);
    CHECK(id.mtime != id2.mtime);
    CHECK(!memcmp(buf, "new!", 4));
    lua_held_release(&h);
    // Rewritten in place shorter, to a size still past the place (20000 bytes, one chunk read,
    // then 10000): refused, not two versions spliced.
    CHECK(layer_put_file("/s.txt", 20000, 4, 0));
    CHECK_EQ(lua_held_read_id(&h, "/s.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    lua_held_release(&h);
    change("/s.txt", false, 10000, NULL, 0, true, DAY_LATER2);
    CHECK_EQ(lua_held_read_id(&h, "/s.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK(h.kind == LUA_HELD_NONE);
    card_end();
}

// The end, already reached (the file closed, its place kept): a request there answers from the
// held mark without opening the file again, and still compares it.
TEST(the_end_reached_compares_the_mark) {
    card_new();
    CHECK(layer_put_file("/e.txt", CHUNK + 100, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    lua_file_mark_t id, id2;
    uint8_t buf[CHUNK];
    CHECK_EQ(lua_held_read_id(&h, "/e.txt", 0, 1, 0, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK_EQ(lua_held_read_id(&h, "/e.txt", CHUNK, 1, 0, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(got, 100u);
    CHECK(h.ended && !h.open);
    uint32_t opens = h.opens;
    memset(&id2, 0, sizeof(id2));
    CHECK_EQ(lua_held_read_id(&h, "/e.txt", CHUNK + 100, 1, 0, &id, buf, CHUNK, &got, &id2),
             FS_OK);
    CHECK_EQ(got, 0u);
    CHECK(!memcmp(&id2, &id, sizeof(id)));
    CHECK_EQ(h.opens, opens);                           // not opened again
    lua_file_mark_t other = id;
    other.gen++;
    CHECK_EQ(lua_held_read_id(&h, "/e.txt", CHUNK + 100, 1, 0, &other, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    lua_held_release(&h);
    card_end();
}

// The files hold (#849): held while the file or directory is open, given back at every close
// (the end, idle, another request, an error, release), never twice.
extern int stub_holders, stub_bad_releases;

TEST(an_open_handle_holds_the_files) {
    card_new();
    CHECK(layer_put_file("/a.bin", 3 * CHUNK + 10, 1, 0));
    CHECK(layer_put_file("/b.bin", 10, 2, 0));
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    char name[32];
    for (int i = 0; i < 40; i++) {          // more than one page of entries
        snprintf(name, sizeof(name), "/d/entry-with-a-long-name-%02d", i);
        CHECK(layer_put_file(name, 1, 3, 0));
    }
    memset(&h, 0, sizeof(h));
    uint8_t buf[CHUNK];
    size_t got;
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // open between requests
    CHECK_EQ(lua_held_read(&h, "/a.bin", CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // the same handle, one hold
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK_EQ(stub_holders, 0);              // idle: closed
    CHECK_EQ(lua_held_read(&h, "/a.bin", 2 * CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // opened again at its place
    CHECK_EQ(lua_held_read(&h, "/a.bin", 3 * CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK(got < CHUNK);
    CHECK_EQ(stub_holders, 0);              // the end: closed
    CHECK_EQ(lua_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);
    CHECK_EQ(lua_held_read(&h, "/b.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 0);              // another file: the first closed, b read to its end
    CHECK_EQ(lua_held_read(&h, "/none", 0, 1, t, buf, CHUNK, &got), FS_NOENT);
    CHECK_EQ(stub_holders, 0);              // not opened: nothing held
    uint32_t used, id0 = 0;
    uint64_t r0 = 0;
    int64_t count;
    CHECK_EQ(lua_held_list(&h, "/d", &r0, &id0, 1, t, buf, 256, &used, &count), FS_OK);
    CHECK(count > 0 && count < 40);
    CHECK_EQ(stub_holders, 1);              // a directory, between pages
    CHECK_EQ(lua_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // the directory closed, the file opened
    CHECK_EQ(lua_held_read(&h, "/a.bin", CHUNK, 2, t, buf, CHUNK, &got), LUA_HELD_CARD_CHANGED);
    CHECK_EQ(stub_holders, 0);              // another card: let go
    r0 = id0 = 0;
    CHECK_EQ(lua_held_list(&h, "/d", &r0, &id0, 1, t, buf, 256, &used, &count), FS_OK);
    CHECK_EQ(stub_holders, 1);
    lua_held_release(&h);
    CHECK_EQ(stub_holders, 0);              // the job's end
    lua_held_release(&h);
    lua_held_idle(&h, t + 10 * LUA_HELD_IDLE_US);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    card_end();
}

#ifdef LUA_TEST_FATFS
// A file is read through the file layer (phase 2, #1196) with FatFs's results as the backend maps
// them: the identity is the first cluster FatFs's own FIL has; a missing file and a name FatFs
// refuses give what f_open() gives (fs_fat_map()). A ':' and a control character are where the layer differs (the user's
// decision, 2026-12-12, with decision 16's messages): FatFs read a ':' as a drive name
// (FR_INVALID_DRIVE) and ended the path at a control character, opening what came before it;
// the layer refuses both paths (FS_INVAL, "invalid name").
TEST(a_file_read_through_the_layer_answers_as_fatfs) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && mount(disk));
    CHECK(fsck_disk_put_file("/f.bin", 10000, 5));
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    memset(&h, 0, sizeof(h));
    uint8_t buf[CHUNK];
    size_t got;
    lua_file_mark_t id;
    CHECK_EQ(lua_held_read_id(&h, "/f.bin", 0, 1, 0, NULL, buf, CHUNK, &got, &id), FS_OK);
    FIL f;
    CHECK_EQ(f_open(&f, "/f.bin", FA_READ), FR_OK);
    CHECK_EQ(id.ino, (uint32_t)f.obj.sclust);
    CHECK(id.ino >= 2);
    f_close(&f);
    lua_held_release(&h);
    static const char *const paths[] = {"/none", "/d", "/d/none/x", "/no/x", "/a*b", "/"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FRESULT want = f_open(&f, paths[i], FA_READ);
        CHECK(want != FR_OK);
        // A directory: FR_NO_FILE asked again, FS_ISDIR on every backend.
        fs_err_t want_err = !strcmp(paths[i], "/d") ? FS_ISDIR : fs_fat_map(want);
        CHECK_EQ(lua_held_read(&h, paths[i], 0, 1, 0, buf, CHUNK, &got), want_err);
        CHECK(h.kind == LUA_HELD_NONE && !h.open);
    }
    CHECK_EQ(f_open(&f, "/a:b", FA_READ), FR_INVALID_DRIVE);
    CHECK_EQ(lua_held_read(&h, "/a:b", 0, 1, 0, buf, CHUNK, &got), FS_INVAL);
    CHECK_EQ(lua_held_read(&h, "/f.bin:x", 0, 1, 0, buf, CHUNK, &got), FS_INVAL);
    CHECK_EQ(f_open(&f, "/f.bin\x01:x", FA_READ), FR_OK);          // FatFs: "/f.bin"
    f_close(&f);
    CHECK_EQ(lua_held_read(&h, "/f.bin\x01:x", 0, 1, 0, buf, CHUNK, &got), FS_INVAL);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}
#endif

// --- deleting while listing (#990) ---------------------------------------------------------

// What happens between two pages of a listing, as core 0 sees it: the directory stays open (a
// sos.dir loop that only removes its own entries: lua_held_is_child()), is closed after
// LUA_HELD_IDLE_US (the script waited), or is let go by another request (a read, a nested loop).
typedef enum { KEEP, IDLE, RELEASE } between_t;

static uint64_t now_t;

static void between(between_t how) {
    now_t += 1000;
    if (how == IDLE)
        lua_held_idle(&h, now_t + LUA_HELD_IDLE_US);
    else if (how == RELEASE)
        lua_held_release(&h);
}

// One page of `dir`: the names, up to `max`; the count.
static int page_names(const char *dir, uint64_t *resume, uint32_t *id, char (*names)[80],
                      int max, int *fr) {
    static uint8_t buf[CHUNK];
    uint32_t used;
    int64_t count;
    *fr = lua_held_list(&h, dir, resume, id, 1, now_t, buf, CHUNK, &used, &count);
    const uint8_t *p = buf;
    int n = 0;
    for (int64_t i = 0; *fr == FS_OK && i < count; i++) {
        if (n < max)
            snprintf(names[n++], 80, "%s", (const char *)p + 5);
        p += 5 + strlen((const char *)p + 5) + 1;
    }
    return *fr == FS_OK ? (int)count : -1;
}

static int index_of(const char *name) {
    int k = -1;
    if (sscanf(name, "entry-with-a-long-name-%d", &k) != 1)
        return -1;
    return k;
}

#define DN 500
static void make_entries(const char *dir, int n, int dirs_every) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    for (int i = 0; i < n; i++) {
        char p[96];
        if (dirs_every && i % dirs_every == 0) {
            snprintf(p, sizeof(p), "%s/entry-with-a-long-name-%04d.d", dir, i);
            CHECK_EQ(fs_mkdir(&FS_SYSTEM, p), FS_OK);
        } else {
            snprintf(p, sizeof(p), "%s/entry-with-a-long-name-%04d.txt", dir, i);
            CHECK(layer_put_file(p, 3, (uint32_t)i, 0));
        }
    }
}

// The common loop: delete each entry as it is given, files and (empty) directories, the
// directory kept open, closed while idle, or let go between pages. Every entry comes once,
// none is skipped, and the directory ends empty.
TEST(deleting_each_entry_given_skips_none) {
    static const between_t hows[] = {KEEP, IDLE, RELEASE};
    for (int w = 0; w < 3; w++) {
        card_new();
        make_entries("/d", DN, 5);                      // every 5th a directory
        memset(&h, 0, sizeof(h));
        now_t = 1000000;
        static bool seen[DN];
        memset(seen, 0, sizeof(seen));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int total = 0, pages = 0;
        int fr;
        int n;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0) {
            pages++;
            for (int i = 0; i < n; i++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < DN && !seen[k]);
                if (k >= 0 && k < DN)
                    seen[k] = true;
                char p[96];
                snprintf(p, sizeof(p), "/d/%.79s", names[i]);
                CHECK(lua_held_is_child(&h, p));
                CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);           // the open directory stays valid
                total++;
            }
            between(hows[w]);
        }
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(total, DN);
        CHECK(pages > 3);
        if (hows[w] == KEEP)
            CHECK_EQ(h.opens, 1u);                      // never opened again
        CHECK_EQ(layer_entries("/d"), 0);              // empty
        lua_held_release(&h);
        card_end();
    }
}

// Deleting entries not given yet (another part of the directory): those never come, every other
// entry comes once, whether the directory is opened again or not.
TEST(deleting_entries_not_given_yet_skips_no_other) {
    static const between_t hows[] = {KEEP, RELEASE};
    for (int w = 0; w < 2; w++) {
        card_new();
        make_entries("/d", DN, 0);
        memset(&h, 0, sizeof(h));
        static bool seen[DN], gone[DN];
        memset(seen, 0, sizeof(seen));
        memset(gone, 0, sizeof(gone));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        int n;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0) {
            for (int i = 0; i < n; i++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < DN && !seen[k] && !gone[k]);
                if (k >= 0 && k < DN)
                    seen[k] = true;
            }
            // Every 7th entry not seen yet goes now.
            for (int k = 0; k < DN; k += 7)
                if (!seen[k] && !gone[k]) {
                    char p[96];
                    snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", k);
                    CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
                    gone[k] = true;
                }
            between(hows[w]);
        }
        CHECK_EQ(fr, FS_OK);
        for (int k = 0; k < DN; k++)
            CHECK(seen[k] != gone[k]);                  // each entry either came or went
        lua_held_release(&h);
        card_end();
    }
}

#ifdef LUA_TEST_FATFS
// Entries made between two pages: one in a slot freed before the place isn't seen; one past it
// (a name too long for any freed slot goes after the last entry) is. Making an entry in the held
// directory lets go of it (lua_host.c), so it is opened again by its place: let go at once, or
// closed while idle (a shell or SFTP made the entries).
TEST(entries_made_between_pages) {
    static const between_t hows[] = {IDLE, RELEASE};
    for (int w = 0; w < 2; w++) {
        fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        CHECK(disk && mount(disk));
        make_entries("/d", DN, 0);
        memset(&h, 0, sizeof(h));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        int n = page_names("/d", &resume, &id, names, 300, &fr);
        CHECK(n > 10 && n < DN);
        char p[96];
        snprintf(p, sizeof(p), "/d/%.79s", names[3]);      // a slot before the place, freed
        CHECK_EQ(f_unlink(p), FR_OK);
        CHECK(fsck_disk_put_file("/d/short", 1, 1));    // fits that slot
        CHECK(fsck_disk_put_file("/d/a-new-entry-whose-name-is-longer-than-any-entry-before-it",
                                 1, 2));
        between(hows[w]);
        bool short_seen = false, long_seen = false;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0)
            for (int i = 0; i < n; i++) {
                short_seen |= !strcmp(names[i], "short");
                long_seen |= !strncmp(names[i], "a-new-entry", 11);
            }
        CHECK_EQ(fr, FS_OK);
        CHECK(!short_seen);
        CHECK(long_seen);
        lua_held_release(&h);
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
}

// A directory that grows between pages past its first cluster keeps its identity: the listing
// goes on, and every new entry comes. Made into a FAT chain (a file right after it), or still
// contiguous with no chain (obj.stat 2): an open DIR of that one goes by the size it opened with
// and misses what grows past it, which is why core 0 lets go of a directory an entry is made in
// (lua_host.c). Here it is let go of, or closed while idle, and opened again by its place.
TEST(a_directory_that_grows_between_pages_goes_on) {
    for (int w = 0; w < 4; w++) {
        bool contiguous = w >= 2;
        fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        CHECK(disk && mount(disk));
        int first = contiguous ? 10 : 50;
        CHECK_EQ(f_mkdir("/d"), FR_OK);
        for (int i = 0; i < first; i++) {
            char p[96];
            snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
            CHECK(fsck_disk_put_file(p, contiguous ? 0 : 3, (uint32_t)i));
        }
        if (!contiguous)
            CHECK(fsck_disk_put_file("/after", 4096, 3));
        memset(&h, 0, sizeof(h));
        static uint8_t small[256];
        uint64_t resume = 0;
        uint32_t id = 0, used;
        int64_t count;
        CHECK_EQ(lua_held_list(&h, "/d", &resume, &id, 1, now_t, small, sizeof(small), &used,
                               &count), FS_OK);
        CHECK(count > 0 && count < first);
        CHECK(h.open);
        DIR held_dir = raw_dir("/d");
        CHECK_EQ(held_dir.obj.stat == 2, contiguous);   // the case each pass is for
        uint32_t first_id = id;
        CHECK_EQ(first_id, (uint32_t)held_dir.obj.sclust);
        FSIZE_t size_before = held_dir.obj.objsize;
        for (int i = first; i < first + 1500; i++) {    // 4 slots each: well past one cluster
            char p[96];
            snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
            CHECK(fsck_disk_put_file(p, 1, (uint32_t)i));   // data clusters between: a chain
        }
        DIR d0;
        CHECK_EQ(f_opendir(&d0, "/d"), FR_OK);
        CHECK(d0.obj.objsize > size_before);            // it did grow
        CHECK_EQ(d0.obj.sclust, first_id);
        f_closedir(&d0);
        between(w % 2 ? RELEASE : IDLE);
        int total = first + 1500;
        static char names[300][80];
        static bool seen[1550];
        memset(seen, 0, sizeof(seen));
        int got = (int)count, n;
        int fr;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0) {
            for (int i = 0; i < n; i++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < total && !seen[k]);
                if (k >= 0 && k < total)
                    seen[k] = true;
            }
            got += n;
        }
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(id, first_id);
        CHECK_EQ(got, total);
        for (int k = first; k < total; k++)
            CHECK(seen[k]);
        lua_held_release(&h);
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
}

// Another writer (a shell, SFTP: not through core 0's Lua requests) grows a contiguous directory
// behind the back of the DIR kept open between pages. Reading on doesn't report damage: the error
// that gives closes the directory and reads on by its place. Every first entry comes once.
TEST(a_directory_grown_by_another_writer_reads_on) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && mount(disk));
    CHECK_EQ(f_mkdir("/c"), FR_OK);
    for (int i = 0; i < 10; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/c/entry-with-a-long-name-%04d.txt", i);
        CHECK(fsck_disk_put_file(p, 0, (uint32_t)i));
    }
    memset(&h, 0, sizeof(h));
    static uint8_t small[256];
    uint64_t resume = 0;
    uint32_t id = 0, used;
    int64_t count;
    CHECK_EQ(lua_held_list(&h, "/c", &resume, &id, 1, now_t, small, sizeof(small), &used,
                           &count), FS_OK);
    CHECK(h.open && raw_dir("/c").obj.stat == 2);
    CHECK(count > 0 && count < 10);
    static bool seen[300];
    memset(seen, 0, sizeof(seen));
    const uint8_t *q = small;
    for (int64_t i = 0; i < count; i++) {
        int k = index_of((const char *)q + 5);
        CHECK(k >= 0 && k < 10);
        if (k >= 0 && k < 10)
            seen[k] = true;
        q += 5 + strlen((const char *)q + 5) + 1;
    }
    for (int i = 10; i < 300; i++) {                    // behind its back: no release
        char p[96];
        snprintf(p, sizeof(p), "/c/entry-with-a-long-name-%04d.txt", i);
        CHECK(fsck_disk_put_file(p, 100, (uint32_t)i));
    }
    CHECK(h.open);
    uint32_t opens = h.opens;
    static char names[300][80];
    int n;
    int fr;
    while ((n = page_names("/c", &resume, &id, names, 300, &fr)) > 0)
        for (int i = 0; i < n; i++) {
            int k = index_of(names[i]);
            CHECK(k >= 0 && k < 300 && !seen[k]);
            if (k >= 0 && k < 300)
                seen[k] = true;
        }
    CHECK_EQ(fr, FS_OK);
    for (int k = 0; k < 10; k++)
        CHECK(seen[k]);
    CHECK(h.opens > opens);                             // it did open again
    lua_held_release(&h);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// A directory damaged past the place (an entry set without its stream entry: FR_INT_ERR on every
// read) is raised, not retried without end. Closed while idle and opened again for the page, it
// isn't "kept": opened once, the error raised. Kept open from the last page: the entries before
// the damage come, then it is opened again by place once (another writer may have grown it) and
// the error is raised. Nothing is held after.
static void damage_sector_after(const lua_held_t *held, fsck_disk_t *disk, uint32_t sectors_on) {
    FATFS *fs = fsck_disk_fs();
    DIR d = raw_dir(held->path);
    CHECK(d.obj.stat == 2);                             // contiguous: offset -> sector directly
    CHECK_EQ(held->id, (uint32_t)d.obj.sclust);
    uint64_t lba = fs->database + (uint64_t)(d.obj.sclust - 2) * fs->csize +
                   held->carry_place / 512 + sectors_on;
    uint8_t sec[512];
    fsck_disk_get(disk, lba, sec);
    int hit = 0;
    for (int i = 0; i < 512; i += 32)
        if (sec[i] == 0xC0 || sec[i] == 0xC1) {         // stream, name: marked unused
            sec[i] &= 0x7F;
            hit++;
        }
    CHECK(hit > 0);
    fsck_disk_put(disk, lba, sec);
}

TEST(a_damaged_directory_is_raised_after_at_most_one_reopen) {
    for (int idle = 0; idle < 2; idle++) {
        fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        CHECK(disk && mount(disk));
        CHECK_EQ(f_mkdir("/d"), FR_OK);
        for (int i = 0; i < 400; i++) {                 // empty files: the directory stays
            char p[96];                                 // contiguous
            snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
            CHECK(fsck_disk_put_file(p, 0, (uint32_t)i));
        }
        memset(&h, 0, sizeof(h));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        CHECK(page_names("/d", &resume, &id, names, 300, &fr) > 0);
        CHECK(h.open && h.has_carry);
        damage_sector_after(&h, disk, 8);               // within the next page
        if (idle)
            between(IDLE);
        uint32_t opens = h.opens;
        int n, pages = 0;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0)
            pages++;                                    // kept: what came before the damage
        CHECK_EQ(n, -1);
        CHECK_EQ(fr, FS_CORRUPT);
        CHECK_EQ(pages, idle ? 0 : 1);
        CHECK_EQ(h.opens, opens + 1);                   // idle: the page's open; kept: by place
        CHECK(h.kind == LUA_HELD_NONE && !h.open);
        lua_held_release(&h);
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
}
#endif

// The entry read for the next page (the carry) removed before that page: it doesn't come. Its
// name as given, or (on FAT) in another ASCII case with a trailing dot (FatFs's own matching),
// drops it from the open directory; a name that can't be compared here (another case of a
// non-ASCII letter, FatFs only) closes the directory, to be opened again by its place; removing
// another entry (one of the first page) keeps the carry.
TEST(a_removed_carry_doesnt_come) {
    for (int w = 0; w < 4; w++) {
#if defined(SOS_EXT4_TWIN_TEST)
        if (w == 1 || w == 3)                           // ext4 matches names as written
            continue;
#elif !defined(LUA_TEST_FATFS)
        if (w == 3)                                     // fs_mem folds ASCII only
            continue;
#endif
        card_new();
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
        for (int i = 0; i < 40; i++) {
            char p[96];
            snprintf(p, sizeof(p), w == 3 ? "/d/\xc3\xa9ntry-%04d" : "/d/entry-%04d", i);
            CHECK(layer_put_file(p, 1, (uint32_t)i, 0));
        }
        memset(&h, 0, sizeof(h));
        static uint8_t small[256];
        uint64_t resume = 0;
        uint32_t id = 0, used;
        int64_t count;
        CHECK_EQ(lua_held_list(&h, "/d", &resume, &id, 1, now_t, small, sizeof(small), &used,
                               &count), FS_OK);
        CHECK(h.has_carry);
        char carry[300], gone[300], p[320];
        snprintf(carry, sizeof(carry), "%s", h.carry.name);
        if (w == 1) {                                   // another spelling of it
            for (char *c = carry; *c; c++)
                if (*c >= 'a' && *c <= 'z')
                    *c = (char)(*c - 'a' + 'A');
            strcat(carry, ".");
        }
        if (w == 3)                                     // É for é: the same to FatFs
            carry[1] = (char)0x89;
        if (w == 2)                                     // another entry, from the first page
            snprintf(carry, sizeof(carry), "%s", (const char *)small + 5);
        snprintf(p, sizeof(p), "/d/%s", carry);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
        snprintf(gone, sizeof(gone), "%s", w == 2 ? carry : h.carry.name);
        lua_held_removed(&h, p);
        CHECK_EQ(h.open, w != 3);
        CHECK_EQ(h.has_carry, w == 2);
        static char names[300][80];
        int got = (int)count, n;
        bool came = false;
        int fr;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0) {
            for (int i = 0; i < n; i++)
                came |= !strcmp(names[i], gone);
            got += n;
        }
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(got, w == 2 ? 40 : 39);                // every other entry, once
        CHECK(!came);
        lua_held_release(&h);
        card_end();
    }
}

// A directory removed and made again between pages (on another first cluster, or inode) isn't
// read on:
// LUA_HELD_FILE_CHANGED, nothing held.
TEST(a_replaced_directory_is_refused) {
    card_new();
    make_entries("/d", 200, 0);
    memset(&h, 0, sizeof(h));
    static char names[300][80];
    uint64_t resume = 0;
    uint32_t id = 0;
    int fr;
    CHECK(page_names("/d", &resume, &id, names, 300, &fr) > 0);
    lua_held_release(&h);                               // another request
    for (int i = 0; i < 200; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/d"), FS_OK);
    CHECK(layer_put_file("/filler", 256 * 1024, 4, 0));   // takes the freed clusters (inode)
    make_entries("/d", 200, 0);
    fs_dir_t d;
    fs_id_t did = {0, 0};
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, "/d"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &did), FS_OK);
    CHECK(did.ino != id);                               // another first cluster (inode)
    fs_closedir(&d);
    uint64_t r = resume;
    uint32_t i2 = id;
    CHECK_EQ(page_names("/d", &r, &i2, names, 300, &fr), -1);
    CHECK_EQ(fr, LUA_HELD_FILE_CHANGED);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    card_end();
}

// Two listings in turn (nested loops): each keeps its own place, so neither repeats or skips.
TEST(two_listings_in_turn_keep_their_places) {
    card_new();
    make_entries("/a", 300, 0);
    make_entries("/b", 300, 0);
    memset(&h, 0, sizeof(h));
    static char names[300][80];
    static bool seen_a[300], seen_b[300];
    uint64_t ra = 0, rb = 0;
    uint32_t ia = 0, ib = 0;
    int fr;
    int na = 1, nb = 1, ta = 0, tb = 0;
    while (na > 0 || nb > 0) {
        if (na > 0 && (na = page_names("/a", &ra, &ia, names, 300, &fr)) > 0)
            for (int i = 0; i < na; i++, ta++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < 300 && !seen_a[k]);
                if (k >= 0 && k < 300)
                    seen_a[k] = true;
            }
        if (nb > 0 && (nb = page_names("/b", &rb, &ib, names, 300, &fr)) > 0)
            for (int i = 0; i < nb; i++, tb++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < 300 && !seen_b[k]);
                if (k >= 0 && k < 300)
                    seen_b[k] = true;
            }
    }
    CHECK_EQ(ta, 300);
    CHECK_EQ(tb, 300);
    lua_held_release(&h);
    card_end();
}

TEST(a_child_of_the_held_directory) {
    memset(&h, 0, sizeof(h));
    CHECK(!lua_held_is_child(&h, "/d/x"));              // nothing held
    h.kind = LUA_HELD_DIR;
    strcpy(h.path, "/d");
    CHECK(lua_held_is_child(&h, "/d/x"));
    CHECK(!lua_held_is_child(&h, "/d"));                // itself
    CHECK(!lua_held_is_child(&h, "/d/x/y"));            // deeper
    CHECK(!lua_held_is_child(&h, "/dx/y"));
    CHECK(!lua_held_is_child(&h, "/x"));
    strcpy(h.path, "/");
    CHECK(lua_held_is_child(&h, "/x"));
    CHECK(!lua_held_is_child(&h, "/"));
    h.kind = LUA_HELD_FILE;
    CHECK(!lua_held_is_child(&h, "/x"));
    memset(&h, 0, sizeof(h));
}

#ifdef LUA_TEST_FATFS
// ---------------------------------------------------------------- the seek to the place (#1036)

// The first name a listing of `dir` going on from `resume` gave before #1036, which read the
// directory from its start up to the place: the first entry whose set starts at or after it ("" at
// the end).
static void readup_first(const char *dir, uint64_t resume, char *out, size_t cap) {
    DIR d;
    FILINFO fi;
    out[0] = '\0';
    CHECK_EQ(f_opendir(&d, dir), FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (d.blk_ofs >= resume) {
            snprintf(out, cap, "%s", fi.fname);
            break;
        }
    }
    f_closedir(&d);
}

// A directory of 3,000 entries listed with a reopen for every page: each page reads about the
// sectors its own entries fill, plus (without a table) the FAT sectors of the chain up to the
// place, never the directory's sectors before it. Before #1036 the last page read 1,056 sectors,
// most of the directory; now 14 with a table and 38 without. The self-check of the map's jumps
// is off here: it walks the chain to compare.
TEST(a_reopen_reads_from_the_place_not_the_start) {
    for (int tables = 1; tables >= 0; tables--) {
        fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        CHECK(disk && mount(disk));
        enum { N = 3000 };
        make_entries("/d", N, 0);                       // files with data: a fragmented chain
        dirtable_ff_enable(0, tables);
        dirtable_ff_verify(0);                          // its check of a map jump walks the chain
        memset(&h, 0, sizeof(h));
        now_t = 1000000;
        static bool seen[N];
        memset(seen, 0, sizeof(seen));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int total = 0, pages = 0;
        uint64_t worst_over = 0, last_reads = 0;
        uint32_t seeks0 = dirtable_ff_stats().seeks;
        int fr;
        int n;
        for (;;) {
            uint64_t before = fsck_disk_sectors_read[0];
            n = page_names("/d", &resume, &id, names, 300, &fr);
            uint64_t reads = fsck_disk_sectors_read[0] - before;
            if (n <= 0)
                break;
            pages++;
            uint64_t own = (uint64_t)n * 160 / 512 + 2;  // 5 entries of 32 B a name
            if (reads > own && reads - own > worst_over)
                worst_over = reads - own;
            last_reads = reads;
            for (int i = 0; i < n; i++, total++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < N && !seen[k]);
                if (k >= 0 && k < N)
                    seen[k] = true;
            }
            between(RELEASE);
        }
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(total, N);
        CHECK(pages > 20);
        // Without a table, the walk reads the chain's FAT sectors: one per 128 clusters passed.
        CHECK(worst_over <= (tables ? 8u : 40u));
        uint32_t jumps = dirtable_ff_stats().seeks - seeks0;
        printf("  tables %s: %d pages, the last read %llu sectors, at most %llu over its own, "
               "%u map jumps, cluster %u B\n", tables ? "on" : "off", pages,
               (unsigned long long)last_reads, (unsigned long long)worst_over, (unsigned)jumps,
               (unsigned)fsck_disk_fs()->csize * 512);
        dirtable_ff_enable(0, 1);
        dirtable_ff_verify(1);
        lua_held_release(&h);
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
}

// ffx_dir_seek() at the edges of a contiguous and of a fragmented directory: the last entry's
// offset is inside (the next read finds the end), the directory's size is past it (FR_INT_ERR,
// and a rewind makes the DIR usable again), an unaligned offset is refused.
TEST(the_seek_at_the_end_of_a_directory) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && mount(disk));
    CHECK_EQ(f_mkdir("/c"), FR_OK);
    for (int i = 0; i < 400; i++) {                    // empty files: no clusters between its own
        char p[96];
        snprintf(p, sizeof(p), "/c/entry-with-a-long-name-%04d.txt", i);
        CHECK(fsck_disk_put_file(p, 0, 0));
    }
    make_entries("/f", 400, 0);                         // files with data: fragmented
    static const char *const dirs[] = {"/c", "/f"};
    for (int k = 0; k < 2; k++) {
        DIR d;
        FILINFO fi, first;
        CHECK_EQ(f_opendir(&d, dirs[k]), FR_OK);
        CHECK_EQ(k == 0, (d.obj.stat & 2) != 0);       // contiguous (no FAT chain), or not
        DWORD size = (DWORD)d.obj.objsize;
        CHECK(size >= 400 * 160 && size % 32 == 0);
        CHECK_EQ(f_readdir(&d, &first), FR_OK);
        CHECK_EQ(ffx_dir_seek(&d, size - 32), FR_OK);   // the last slot: inside, then the end
        CHECK_EQ(f_readdir(&d, &fi), FR_OK);
        CHECK(!fi.fname[0]);
        CHECK_EQ(ffx_dir_seek(&d, size), FR_INT_ERR);   // one past the last slot
        CHECK_EQ(f_rewinddir(&d), FR_OK);
        CHECK_EQ(f_readdir(&d, &fi), FR_OK);
        CHECK(!strcmp(fi.fname, first.fname));
        CHECK_EQ(ffx_dir_seek(&d, 33), FR_INVALID_PARAMETER);
        CHECK_EQ(ffx_dir_seek(&d, 0), FR_OK);
        CHECK_EQ(f_readdir(&d, &fi), FR_OK);
        CHECK(!strcmp(fi.fname, first.fname));
        f_closedir(&d);
    }
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// A listing's place at the very end (all given, then asked again after a reopen) and one past the
// directory's size: both end with nothing, the second by the seek past the directory's space,
// which the FatFs backend reads as the end.
TEST(a_place_at_or_past_the_end) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && mount(disk));
    make_entries("/d", 400, 0);
    memset(&h, 0, sizeof(h));
    static char names[300][80];
    uint64_t resume = 0;
    uint32_t id = 0;
    int fr;
    int total = 0, n;
    while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0) {
        total += n;
        between(RELEASE);
    }
    CHECK_EQ(total, 400);
    lua_held_release(&h);
    CHECK_EQ(page_names("/d", &resume, &id, names, 300, &fr), 0);   // at the end, reopened
    CHECK_EQ(fr, FS_OK);
    CHECK(resume < raw_dir("/d").obj.objsize);          // inside the directory's space
    uint32_t past = (uint32_t)raw_dir("/d").obj.objsize;      // the first place past it
    lua_held_release(&h);
    uint64_t r = past;
    uint32_t i2 = id;
    CHECK_EQ(page_names("/d", &r, &i2, names, 300, &fr), 0);
    CHECK_EQ(fr, FS_OK);
    CHECK(h.kind == LUA_HELD_DIR && h.ended && !h.open);   // the end, by the seek
    lua_held_release(&h);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// A place the backend never gives (not a multiple of FatFs's 32-byte entries: only a damaged
// iterator on core 1 could send one) ends the listing cleanly, as a place past the end does:
// FR_OK and nothing, not "invalid name", and nothing left open. A listing from a real place
// afterwards goes on as before.
TEST(a_place_that_is_no_place_ends_the_listing) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && mount(disk));
    make_entries("/d", 400, 0);
    memset(&h, 0, sizeof(h));
    static char names[300][80];
    uint64_t resume = 0;
    uint32_t id = 0;
    int fr;
    int n = page_names("/d", &resume, &id, names, 300, &fr);
    CHECK(n > 0 && n < 400);
    CHECK_EQ(resume % 32, 0u);
    lua_held_release(&h);
    char want[FF_LFN_BUF + 1];
    readup_first("/d", resume, want, sizeof(want));
    const uint64_t bad[] = { resume + 1, resume - 31, raw_dir("/d").obj.objsize + 1 };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint64_t r = bad[i];
        uint32_t i2 = id;
        CHECK_EQ(page_names("/d", &r, &i2, names, 300, &fr), 0);
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(r, bad[i]);                            // the place stays as it was
        CHECK_EQ(i2, id);
        CHECK(h.kind == LUA_HELD_DIR && h.ended && !h.open);
        CHECK_EQ(stub_holders, 0);                      // nothing held
        lua_held_release(&h);
    }
    uint64_t r = resume;
    uint32_t i2 = id;
    CHECK(page_names("/d", &r, &i2, names, 300, &fr) > 0);
    CHECK_EQ(fr, FS_OK);
    CHECK(!strcmp(names[0], want));
    lua_held_release(&h);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// A directory removed and made again at the same first cluster (so the identity check passes),
// longer or shorter than before: the listing goes on as the read-up did, the longer one by the
// seek, the shorter one (the place past its end) as the end.
TEST(a_remade_directory_with_the_same_first_cluster) {
    for (int longer = 1; longer >= 0; longer--) {
        fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        CHECK(disk && mount(disk));
        make_entries("/d", 200, 0);
        memset(&h, 0, sizeof(h));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        CHECK(page_names("/d", &resume, &id, names, 300, &fr) > 0);
        lua_held_release(&h);
        for (int i = 0; i < 200; i++) {
            char p[96];
            snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
            CHECK_EQ(f_unlink(p), FR_OK);
        }
        CHECK_EQ(f_unlink("/d"), FR_OK);
        fsck_disk_fs()->last_clst = id - 1;              // FatFs allocates from the next one
        CHECK_EQ(f_mkdir("/d"), FR_OK);
        int m = longer ? 400 : 20;
        for (int i = 0; i < m; i++) {
            char p[96];
            snprintf(p, sizeof(p), longer ? "/d/another-long-name-for-it-%04d.txt" : "/d/s%02d", i);
            CHECK(fsck_disk_put_file(p, 0, 0));
        }
        DIR d;
        CHECK_EQ(f_opendir(&d, "/d"), FR_OK);
        CHECK_EQ(d.obj.sclust, id);                     // the same first cluster
        CHECK_EQ(longer, d.obj.objsize >= resume);
        f_closedir(&d);
        char want[FF_LFN_BUF + 1];
        readup_first("/d", resume, want, sizeof(want));
        uint64_t r = resume;
    uint32_t i2 = id;
        {
            int n = page_names("/d", &r, &i2, names, 300, &fr);
            CHECK_EQ(fr, FS_OK);
            CHECK(longer ? n > 0 && !strcmp(names[0], want) : n == 0 && !want[0]);
        }
        CHECK_EQ(longer, raw_dir("/d").obj.objsize > resume);  // the place inside it, or past
        lua_held_release(&h);
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
}

// A longer set made in freed slots around the place (the place after the last set given). Freed
// with the one before it, the last set given leaves room for the longer set before the place: it
// ends before it, and the seek lands on the next set. Freed with the next set (not given yet),
// it leaves room for one that starts before the place and covers it: the seek lands on one of its
// secondary entries, which FatFs skips. Either way the listing goes on with the first set that
// starts at or after the place, as the read-up did, and the new set (started before the place)
// doesn't come, as before.
TEST(a_place_inside_a_newer_longer_set) {
    for (int over = 0; over < 2; over++) {
        fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        CHECK(disk && mount(disk));
        CHECK_EQ(f_mkdir("/d"), FR_OK);
        for (int i = 0; i < 1000; i++) {               // 3 entries each: 96 B a set
            char p[32];
            snprintf(p, sizeof(p), "/d/s%04d", i);
            CHECK(fsck_disk_put_file(p, 0, 0));
        }
        memset(&h, 0, sizeof(h));
        static char names[600][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        int n = page_names("/d", &resume, &id, names, 600, &fr);
        CHECK(n > 10 && n < 1000);
        lua_held_release(&h);
        int k = -1;
        sscanf(names[n - 1], "s%d", &k);
        char p[96];
        if (over)
            snprintf(p, sizeof(p), "/d/s%04d", k + 1);  // the next set, not given yet
        else
            snprintf(p, sizeof(p), "/d/%s", names[n - 2]);
        CHECK_EQ(f_unlink(p), FR_OK);
        snprintf(p, sizeof(p), "/d/%s", names[n - 1]);
        CHECK_EQ(f_unlink(p), FR_OK);
        static const char longname[] = "a-name-of-five-entries-in-the-freed-slots";   // 5 entries
        snprintf(p, sizeof(p), "/d/%s", longname);
        CHECK(fsck_disk_put_file(p, 0, 0));
        DIR d;
        FILINFO fi;
        CHECK_EQ(f_opendir(&d, "/d"), FR_OK);
        DWORD at = 0;
        while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
            if (!strcmp(fi.fname, longname))
                at = d.blk_ofs;
        f_closedir(&d);
        CHECK(at < resume);                             // starts before the place
        CHECK_EQ(at + 5 * 32 > resume, over);           // and covers it, or ends before it
        char want[FF_LFN_BUF + 1];
        readup_first("/d", resume, want, sizeof(want));
        char next[16];
        snprintf(next, sizeof(next), "s%04d", k + 1 + over);
        CHECK(!strcmp(want, next));
        uint64_t r = resume;
    uint32_t i2 = id;
        int m = page_names("/d", &r, &i2, names, 600, &fr);
        CHECK_EQ(fr, FS_OK);
        CHECK(m > 0 && !strcmp(names[0], want));
        for (int i = 0; i < m; i++)
            CHECK(strcmp(names[i], longname));
        lua_held_release(&h);
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
}

#endif
// FatFs's directory layout: run only over the FatFs backend.
static void fatfs_layout_tests(void) {
#ifdef LUA_TEST_FATFS
    RUN(a_file_read_through_the_layer_answers_as_fatfs);
    RUN(entries_made_between_pages);
    RUN(a_directory_that_grows_between_pages_goes_on);
    RUN(a_directory_grown_by_another_writer_reads_on);
    RUN(a_damaged_directory_is_raised_after_at_most_one_reopen);
    RUN(a_reopen_reads_from_the_place_not_the_start);
    RUN(the_seek_at_the_end_of_a_directory);
    RUN(a_place_at_or_past_the_end);
    RUN(a_place_that_is_no_place_ends_the_listing);
    RUN(a_remade_directory_with_the_same_first_cluster);
    RUN(a_place_inside_a_newer_longer_set);
#endif
}

TEST_MAIN(
    RUN(an_open_handle_holds_the_files);
    RUN(identity_refuses_a_replaced_or_cut_file);
    RUN(a_file_rewritten_in_place_is_refused);
    RUN(the_end_reached_compares_the_mark);
    RUN(a_file_is_opened_once_and_read_whole);
    RUN(a_held_file_cant_be_replaced_and_a_card_change_refuses);
    RUN(a_directory_is_opened_once_and_each_entry_comes_once);
    RUN(an_idle_handle_is_closed_and_reopened_at_its_place);
    RUN(deleting_each_entry_given_skips_none);
    RUN(deleting_entries_not_given_yet_skips_no_other);
    RUN(a_removed_carry_doesnt_come);
    RUN(a_replaced_directory_is_refused);
    RUN(two_listings_in_turn_keep_their_places);
    RUN(a_child_of_the_held_directory);
    fatfs_layout_tests();
)
