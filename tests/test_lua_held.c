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
        *fr = lua_held_read(&h, path, total, card, buf, CHUNK, &got);
        if (*fr != FR_OK || got == 0)
            return total;
        CHECK(total + got <= cap);
        memcpy(out + total, buf, got);
        total += got;
    }
}

TEST(a_file_is_opened_once_and_read_whole) {
    fsck_disk_t *disk = fsck_disk_fat32(1);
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
    CHECK_EQ(lua_held_read(&h, "/big.bin", 0, 1, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(lua_held_read(&h, "/big.bin", 50000, 1, buf, CHUNK, &got), FR_OK);
    CHECK_EQ(got, (UINT)CHUNK);
    CHECK_EQ(buf[0], fsck_disk_pattern("/big.bin", 7, 50000));
    CHECK_EQ(h.opens, 3u);
    lua_held_release(&h);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST(a_held_file_cant_be_replaced_and_a_card_change_refuses) {
    fsck_disk_t *disk = fsck_disk_fat32(1);
    CHECK(disk && fsck_disk_mount(disk));
    CHECK(fsck_disk_put_file("/m.lua", 20000, 3));
    memset(&h, 0, sizeof(h));
    UINT got;
    uint8_t buf[CHUNK];
    CHECK_EQ(lua_held_read(&h, "/m.lua", 0, 5, buf, CHUNK, &got), FR_OK);
    CHECK(h.open);
    // Another shell's rm or a download's replace, mid-read: refused, not spliced.
    CHECK_EQ(f_unlink("/m.lua"), FR_LOCKED);
    CHECK_EQ(f_rename("/m.lua", "/n.lua"), FR_LOCKED);
    // The card changed (another generation): the next chunk is refused and nothing stays held.
    CHECK_EQ(lua_held_read(&h, "/m.lua", CHUNK, 6, buf, CHUNK, &got), LUA_HELD_CARD_CHANGED);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    CHECK_EQ(f_unlink("/m.lua"), FR_OK);                // released: the lock is gone
    // A missing file: its error, nothing held.
    CHECK_EQ(lua_held_read(&h, "/m.lua", 0, 6, buf, CHUNK, &got), FR_NO_FILE);
    CHECK(h.kind == LUA_HELD_NONE && !h.open);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// sos.list's loop (lua_core1.c l_list): pages from the running count until one is empty.
TEST(a_directory_is_opened_once_and_each_entry_comes_once) {
    fsck_disk_t *disk = fsck_disk_fat32(1);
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
        CHECK_EQ(lua_held_list(&h, "/d", n, 1, buf, CHUNK, &used, &count), FR_OK);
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
    CHECK_EQ(lua_held_list(&h, "/d", 10, 1, buf, CHUNK, &used, &count), FR_OK);
    CHECK(count > 0);
    CHECK_EQ(h.opens, 2u);
    // Another request (a read) lets go of the directory.
    UINT got;
    CHECK(fsck_disk_put_file("/f", 10, 1));
    CHECK_EQ(lua_held_read(&h, "/f", 0, 1, buf, CHUNK, &got), FR_OK);
    CHECK(h.kind == LUA_HELD_FILE);
    lua_held_release(&h);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST_MAIN(
    RUN(a_file_is_opened_once_and_read_whole);
    RUN(a_held_file_cant_be_replaced_and_a_card_change_refuses);
    RUN(a_directory_is_opened_once_and_each_entry_comes_once);
)
