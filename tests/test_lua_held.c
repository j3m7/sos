// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_held.c on a FatFs image: a file read in chunks is opened once and
// read in order; a directory listed in pages is opened once and every entry comes once; a card
// change refuses the next chunk; the held file can't be replaced meanwhile (FR_LOCKED); after
// release nothing is held (#517).

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "fsck_disk.h"
#include "lua/lua_held.h"
#include "test.h"

#define CHUNK 4096

static lua_held_t h;

// sos.read's loop (lua_core1.c read_file): chunks from 0 until one comes back empty.
static size_t read_all(const char *path, uint32_t card, uint8_t *out, size_t cap, FRESULT *fr) {
    size_t total = 0;
    uint8_t buf[CHUNK];
    for (;;) {
        UINT got = 0;
        *fr = lua_held_read(&h, path, total, card, 0, buf, CHUNK, &got);
        if (*fr != FR_OK || got == 0)
            return total;
        CHECK(total + got <= cap);
        memcpy(out + total, buf, got);
        total += got;
    }
}

TEST(a_file_is_opened_once_and_read_whole) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK(fsck_disk_put_file("/big.bin", 100000, 7));   // 25 chunks
    memset(&h, 0, sizeof(h));
    static uint8_t out[100000];
    FRESULT fr;
    CHECK_EQ(read_all("/big.bin", 1, out, sizeof(out), &fr), (size_t)100000);
    CHECK_EQ(fr, FR_OK);
    CHECK_EQ(h.opens, 1u);
    for (uint32_t i = 0; i < 100000; i += 997)
        CHECK_EQ(out[i], fsck_disk_pattern("/big.bin", 7, i));
    CHECK(!h.open);                                     // the end let go of the file
    // Read again from the start: opened again (the end closed it).
    CHECK_EQ(read_all("/big.bin", 1, out, sizeof(out), &fr), (size_t)100000);
    CHECK_EQ(h.opens, 2u);
    // An offset that jumps: a seek, not a reopen.
    UINT got;
    uint8_t buf[CHUNK];
    CHECK_EQ(lua_held_read(&h, "/big.bin", 0, 1, 0, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(lua_held_read(&h, "/big.bin", 50000, 1, 0, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(got, (UINT)CHUNK);
    CHECK_EQ(buf[0], fsck_disk_pattern("/big.bin", 7, 50000));
    CHECK_EQ(h.opens, 3u);
    lua_held_release(&h);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST(a_held_file_cant_be_replaced_and_a_card_change_refuses) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK(fsck_disk_put_file("/m.lua", 20000, 3));
    memset(&h, 0, sizeof(h));
    UINT got;
    uint8_t buf[CHUNK];
    CHECK_EQ(lua_held_read(&h, "/m.lua", 0, 5, 0, buf, CHUNK, &got), FR_OK);
    CHECK(h.open);
    // Another shell's rm or a download's replace, mid-read: refused, not spliced.
    CHECK_EQ(f_unlink("/m.lua"), FR_LOCKED);
    CHECK_EQ(f_rename("/m.lua", "/n.lua"), FR_LOCKED);
    // The card changed (another generation): the next chunk is refused and nothing stays held.
    CHECK_EQ(lua_held_read(&h, "/m.lua", CHUNK, 6, 0, buf, CHUNK, &got), LUA_HELD_CARD_CHANGED);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    CHECK_EQ(f_unlink("/m.lua"), FR_OK);                // released: the lock is gone
    // A missing file: its error, nothing held.
    CHECK_EQ(lua_held_read(&h, "/m.lua", 0, 6, 0, buf, CHUNK, &got), FR_NO_FILE);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// sos.list's loop (lua_core1.c l_list): pages from the running count until one is empty.
TEST(a_directory_is_opened_once_and_each_entry_comes_once) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    enum { N = 600 };                                   // long names: several pages
    for (int i = 0; i < N; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/d/a-rather-long-file-name-%04d.txt", i);
        CHECK(fsck_disk_put_file(p, 10, (uint32_t)i));
    }
    memset(&h, 0, sizeof(h));
    static bool seen[N];
    memset(seen, 0, sizeof(seen));
    uint8_t buf[CHUNK];
    uint32_t n = 0, pages = 0;
    for (;;) {
        uint32_t used;
        int64_t count;
        CHECK_EQ(lua_held_list(&h, "/d", n, 1, 0, buf, CHUNK, &used, &count), FR_OK);
        if (!count)
            break;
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
    // A page asked out of order starts the directory again.
    uint32_t used;
    int64_t count;
    CHECK_EQ(lua_held_list(&h, "/d", 10, 1, 0, buf, CHUNK, &used, &count), FR_OK);
    CHECK(count > 0);
    CHECK_EQ(h.opens, 2u);
    // Another request (a read) lets go of the directory.
    UINT got;
    CHECK(fsck_disk_put_file("/f", 10, 1));
    CHECK_EQ(lua_held_read(&h, "/f", 0, 1, 0, buf, CHUNK, &got), FR_OK);
    CHECK(h.kind == LUA_HELD_FILE);
    lua_held_release(&h);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// A script that reads a chunk and then waits doesn't keep the file locked: after
// LUA_HELD_IDLE_US the handle is closed, the file can go, and the next chunk opens it again at
// the right place (or says it's gone).
TEST(an_idle_handle_is_closed_and_reopened_at_its_place) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK(fsck_disk_put_file("/w.bin", 20000, 9));
    memset(&h, 0, sizeof(h));
    UINT got;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read(&h, "/w.bin", 0, 1, t, buf, CHUNK, &got), FR_OK);
    lua_held_idle(&h, t + LUA_HELD_IDLE_US - 1);
    CHECK(h.open);                                      // not yet
    CHECK_EQ(f_rename("/w.bin", "/x.bin"), FR_LOCKED);
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK(!h.open);
    CHECK_EQ(f_rename("/w.bin", "/x.bin"), FR_OK);     // no longer locked
    CHECK_EQ(f_rename("/x.bin", "/w.bin"), FR_OK);
    t += 5000000;
    CHECK_EQ(lua_held_read(&h, "/w.bin", CHUNK, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(got, (UINT)CHUNK);                         // not taken for the end
    CHECK_EQ(buf[0], fsck_disk_pattern("/w.bin", 9, CHUNK));
    CHECK_EQ(h.opens, 2u);
    // Idle again, and the file removed meanwhile: the next chunk says so.
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK_EQ(f_unlink("/w.bin"), FR_OK);
    CHECK_EQ(lua_held_read(&h, "/w.bin", 2 * CHUNK, 1, t + 3000000, buf, CHUNK, &got),
             FR_NO_FILE);
    CHECK(h.kind == LUA_HELD_NONE);
    // A directory listed in pages, idle between them: every entry still comes once.
    CHECK_EQ(f_mkdir("/e"), FR_OK);
    enum { N = 300 };
    for (int i = 0; i < N; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/e/another-long-entry-name-%04d.dat", i);
        CHECK(fsck_disk_put_file(p, 1, (uint32_t)i));
    }
    static bool seen[N];
    memset(seen, 0, sizeof(seen));
    uint32_t n = 0;
    for (;;) {
        uint32_t used;
        int64_t count;
        t += 3000000;
        CHECK_EQ(lua_held_list(&h, "/e", n, 1, t, buf, CHUNK, &used, &count), FR_OK);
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
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// sos.lines (#698): chunks with script code between them, the file closed (idle) and opened
// again by name each time. The identity from the first chunk refuses a replaced file and a cut
// one (no splice); an appended one is read on.
TEST(identity_refuses_a_replaced_or_cut_file) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK(fsck_disk_put_file("/l.txt", 20000, 3));
    CHECK(fsck_disk_put_file("/other", 20000, 4));
    memset(&h, 0, sizeof(h));
    UINT got;
    uint32_t id, id2;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 0, 1, t, 0, buf, CHUNK, &got, &id), FR_OK);
    CHECK(id >= 2);
    // Another request between chunks (a read of another file), then the same file: read on.
    CHECK_EQ(lua_held_read(&h, "/other", 0, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", CHUNK, 1, t, id, buf, CHUNK, &got, &id2), FR_OK);
    CHECK_EQ(id2, id);
    CHECK_EQ(buf[0], fsck_disk_pattern("/l.txt", 3, CHUNK));
    // Appended to while closed: read on, the new bytes included.
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    FIL f;
    CHECK_EQ(f_open(&f, "/l.txt", FA_WRITE | FA_OPEN_APPEND), FR_OK);
    UINT bw;
    CHECK_EQ(f_write(&f, "tail", 4, &bw), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 20000, 1, t, id, buf, CHUNK, &got, &id2), FR_OK);
    CHECK_EQ(got, 4u);
    CHECK(!memcmp(buf, "tail", 4));
    // Replaced (another file renamed over it) while closed: refused, nothing read.
    lua_held_release(&h);
    CHECK_EQ(f_unlink("/l.txt"), FR_OK);
    CHECK_EQ(f_rename("/other", "/l.txt"), FR_OK);
    got = 99;
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 2 * CHUNK, 1, t, id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK_EQ(got, 0u);
    CHECK(h.kind == LUA_HELD_NONE);                    // nothing held after
    // Cut below the place reached: refused; at the place exactly: the end.
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 0, 1, t, 0, buf, CHUNK, &got, &id), FR_OK);
    lua_held_release(&h);
    CHECK_EQ(f_open(&f, "/l.txt", FA_WRITE), FR_OK);
    CHECK_EQ(f_lseek(&f, 5000), FR_OK);
    CHECK_EQ(f_truncate(&f), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 2 * CHUNK, 1, t, id, buf, CHUNK, &got, &id2),
             LUA_HELD_FILE_CHANGED);
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 5000, 1, t, id, buf, CHUNK, &got, &id2), FR_OK);
    CHECK_EQ(got, 0u);
    // Without an identity to check (sos.read, require), as before: no refusal.
    CHECK_EQ(lua_held_read_id(&h, "/l.txt", 0, 1, t, 0, buf, CHUNK, &got, &id2), FR_OK);
    CHECK_EQ(id2, id);
    lua_held_release(&h);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// The files hold (#849): held while the file or directory is open, given back at every close
// (the end, idle, another request, an error, release), never twice.
extern int stub_holders, stub_bad_releases;

TEST(an_open_handle_holds_the_files) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK(fsck_disk_put_file("/a.bin", 3 * CHUNK + 10, 1));
    CHECK(fsck_disk_put_file("/b.bin", 10, 2));
    CHECK(f_mkdir("/d") == FR_OK);
    char name[32];
    for (int i = 0; i < 40; i++) {          // more than one page of entries
        snprintf(name, sizeof(name), "/d/entry-with-a-long-name-%02d", i);
        CHECK(fsck_disk_put_file(name, 1, 3));
    }
    memset(&h, 0, sizeof(h));
    uint8_t buf[CHUNK];
    UINT got;
    uint64_t t = 1000000;
    CHECK_EQ(lua_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(stub_holders, 1);              // open between requests
    CHECK_EQ(lua_held_read(&h, "/a.bin", CHUNK, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(stub_holders, 1);              // the same handle, one hold
    lua_held_idle(&h, t + LUA_HELD_IDLE_US);
    CHECK_EQ(stub_holders, 0);              // idle: closed
    CHECK_EQ(lua_held_read(&h, "/a.bin", 2 * CHUNK, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(stub_holders, 1);              // opened again at its place
    CHECK_EQ(lua_held_read(&h, "/a.bin", 3 * CHUNK, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK(got < CHUNK);
    CHECK_EQ(stub_holders, 0);              // the end: closed
    CHECK_EQ(lua_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(stub_holders, 1);
    CHECK_EQ(lua_held_read(&h, "/b.bin", 0, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(stub_holders, 0);              // another file: the first closed, b read to its end
    CHECK_EQ(lua_held_read(&h, "/none", 0, 1, t, buf, CHUNK, &got), FR_NO_FILE);
    CHECK_EQ(stub_holders, 0);              // not opened: nothing held
    uint32_t used;
    int64_t count;
    CHECK_EQ(lua_held_list(&h, "/d", 0, 1, t, buf, 256, &used, &count), FR_OK);
    CHECK(count > 0 && count < 40);
    CHECK_EQ(stub_holders, 1);              // a directory, between pages
    CHECK_EQ(lua_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(stub_holders, 1);              // the directory closed, the file opened
    CHECK_EQ(lua_held_read(&h, "/a.bin", CHUNK, 2, t, buf, CHUNK, &got), LUA_HELD_CARD_CHANGED);
    CHECK_EQ(stub_holders, 0);              // another card: let go
    CHECK_EQ(lua_held_list(&h, "/d", 0, 1, t, buf, 256, &used, &count), FR_OK);
    CHECK_EQ(stub_holders, 1);
    lua_held_release(&h);
    CHECK_EQ(stub_holders, 0);              // the job's end
    lua_held_release(&h);
    lua_held_idle(&h, t + 10 * LUA_HELD_IDLE_US);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST_MAIN(
    RUN(an_open_handle_holds_the_files);
    RUN(identity_refuses_a_replaced_or_cut_file);
    RUN(a_file_is_opened_once_and_read_whole);
    RUN(a_held_file_cant_be_replaced_and_a_card_change_refuses);
    RUN(a_directory_is_opened_once_and_each_entry_comes_once);
    RUN(an_idle_handle_is_closed_and_reopened_at_its_place);
)
