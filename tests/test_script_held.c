// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/script/script_held.c: a file read in chunks is opened once and read in order; a
// directory listed in pages is opened once and every entry comes once; a card change refuses the
// next chunk; the held file can't be replaced meanwhile (FS_BUSY); after release nothing is held
// (#517). Files and directories are read through the file layer, as in the firmware, and the
// tests change the card through it too. Built two ways: over the layer's card in memory
// (src/fs/fs_mem.c) and over ext4 (its twin).

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "layer_files.h"
#include "script/script_held.h"
#include "test.h"

#define CHUNK 4096

static script_held_t h;

// 2026-12-28 and 2026-12-29, 00:00 UTC: a day after the files were made, and the next.
#define DAY_LATER  1798416000
#define DAY_LATER2 1798502400

// An empty card, mounted, the layer on it; card_end() lets it go.
static void card_new(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_mem_set_time(1798329600);        // 2026-12-27 00:00 UTC: files made now have a time
    fs_init(&fs_mem_backend);
}

static void card_end(void) {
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

// sos.read's loop (lua_core1.c read_file): chunks from 0 until one comes back empty.
static size_t read_all(const char *path, uint32_t card, uint8_t *out, size_t cap, int *fr) {
    size_t total = 0;
    uint8_t buf[CHUNK];
    for (;;) {
        size_t got = 0;
        *fr = script_held_read(&h, path, total, card, 0, buf, CHUNK, &got);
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
    CHECK_EQ(script_held_read(&h, "/big.bin", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(script_held_read(&h, "/big.bin", 50000, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);
    CHECK_EQ(buf[0], layer_pattern("/big.bin", 7, 50000));
    CHECK_EQ(h.opens, 3u);
    script_held_release(&h);
    CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
    card_end();
}

// Root replaces the file a script is reading (ext4.md §4.3): the next chunk fails, nothing stays
// held, and the file can be read again from its start.
TEST(root_takes_a_held_file) {
    card_new();
    CHECK(layer_put_file("/m.lua", 20000, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    uint8_t buf[CHUNK];
    CHECK_EQ(script_held_read(&h, "/m.lua", 0, 5, 0, buf, CHUNK, &got), FS_OK);
    CHECK(layer_put_file("/new.lua", 20000, 4, 0));
    CHECK_EQ(fs_rename(&FS_ROOT, "/new.lua", "/m.lua", FS_RENAME_REPLACE), FS_OK);
    CHECK_EQ(script_held_read(&h, "/m.lua", CHUNK, 5, 0, buf, CHUNK, &got), FS_REVOKED);
    CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
    CHECK_EQ(script_held_read(&h, "/m.lua", 0, 6, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, CHUNK);
    script_held_release(&h);
}

TEST(a_held_file_cant_be_replaced_and_a_card_change_refuses) {
    card_new();
    CHECK(layer_put_file("/m.lua", 20000, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    uint8_t buf[CHUNK];
    CHECK_EQ(script_held_read(&h, "/m.lua", 0, 5, 0, buf, CHUNK, &got), FS_OK);
    CHECK(h.open);
    // The same user's rm or a download's replace, mid-read: refused, not spliced.
    CHECK_EQ(fs_remove(&FS_USER, "/m.lua"), FS_BUSY);
    CHECK_EQ(fs_rename(&FS_USER, "/m.lua", "/n.lua", 0), FS_BUSY);
    // The card changed (another generation): the next chunk is refused and nothing stays held.
    CHECK_EQ(script_held_read(&h, "/m.lua", CHUNK, 6, 0, buf, CHUNK, &got), SCRIPT_HELD_CARD_CHANGED);
    CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/m.lua"), FS_OK);                // released: the lock is gone
    // A missing file: its error, nothing held.
    CHECK_EQ(script_held_read(&h, "/m.lua", 0, 6, 0, buf, CHUNK, &got), FS_NOENT);
    CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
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
        CHECK_EQ(script_held_list(&h, "/d", &resume, &id, 1, 0, buf, CHUNK, &used, &count), FS_OK);
        if (!count)
            break;
        if (!pages)
            after_first = resume;           // a place the backend gave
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
    CHECK_EQ(script_held_list(&h, "/d", &early, &no_id, 1, 0, buf, CHUNK, &used, &count), FS_OK);
    CHECK(count > 0);
    CHECK_EQ(h.opens, 2u);
    // Another request (a read) lets go of the directory.
    size_t got;
    CHECK(layer_put_file("/f", 10, 1, 0));
    CHECK_EQ(script_held_read(&h, "/f", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK(h.kind == SCRIPT_HELD_FILE);
    script_held_release(&h);
    card_end();
}

// A script that reads a chunk and then waits doesn't keep the file locked: after
// SCRIPT_HELD_IDLE_US the handle is closed, the file can go, and the next chunk opens it again at
// the right place (or says it's gone).
TEST(an_idle_handle_is_closed_and_reopened_at_its_place) {
    card_new();
    CHECK(layer_put_file("/w.bin", 20000, 9, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(script_held_read(&h, "/w.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US - 1);
    CHECK(h.open);                                      // not yet
    CHECK_EQ(fs_rename(&FS_USER, "/w.bin", "/x.bin", 0), FS_BUSY);
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    CHECK(!h.open);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/w.bin", "/x.bin", 0), FS_OK);     // no longer locked
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/x.bin", "/w.bin", 0), FS_OK);
    t += 5000000;
    CHECK_EQ(script_held_read(&h, "/w.bin", CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);                         // not taken for the end
    CHECK_EQ(buf[0], layer_pattern("/w.bin", 9, CHUNK));
    CHECK_EQ(h.opens, 2u);
    // Idle again, and the file removed meanwhile: the next chunk says so.
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/w.bin"), FS_OK);
    CHECK_EQ(script_held_read(&h, "/w.bin", 2 * CHUNK, 1, t + 3000000, buf, CHUNK, &got),
             FS_NOENT);
    CHECK(h.kind == SCRIPT_HELD_NONE);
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
        CHECK_EQ(script_held_list(&h, "/e", &resume, &id, 1, t, buf, CHUNK, &used, &count), FS_OK);
        script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);        // closed between every two pages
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
    script_held_release(&h);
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
    script_file_mark_t id, id2;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK(id.ino >= 2);
    CHECK_EQ(id.size, 20000u);
    CHECK(id.mtime != 0);
    // Another request between chunks (a read of another file), then the same file: read on.
    CHECK_EQ(script_held_read(&h, "/other", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(script_held_read_id(&h, "/l.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK(!memcmp(&id2, &id, sizeof(id)));
    CHECK_EQ(buf[0], layer_pattern("/l.txt", 3, CHUNK));
    // Appended to while closed, a day later: read on, the new bytes included (it grew, so its
    // new time is an append's), and the next chunk carries the new mark.
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    change("/l.txt", true, 0, "tail", 4, false, DAY_LATER);
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 20000, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(got, 4u);
    CHECK(!memcmp(buf, "tail", 4));
    CHECK_EQ(id2.ino, id.ino);
    CHECK_EQ(id2.size, 20004u);
    CHECK(id2.mtime != id.mtime);
    // Replaced (another file renamed over it) while closed: refused, nothing read.
    script_held_release(&h);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/l.txt"), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/other", "/l.txt", 0), FS_OK);
    got = 99;
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 2 * CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    CHECK_EQ(got, 0u);
    CHECK(h.kind == SCRIPT_HELD_NONE);                    // nothing held after
    // Cut, below the place reached or not: refused, whatever the time (no append shrinks it).
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    script_held_release(&h);
    change("/l.txt", false, 5000, NULL, 0, true, DAY_LATER);
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 2 * CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 5000, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    CHECK_EQ(script_held_read_id(&h, "/l.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    // Without a mark to check (sos.read, require), as before: no refusal.
    CHECK_EQ(script_held_read_id(&h, "/l.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(id2.ino, id.ino);
    script_held_release(&h);
    card_end();
}

// #1270: a rewrite in place keeps the identity (the inode and generation): the same size with
// another time is refused. And the generation is compared with the inode.
TEST(a_file_rewritten_in_place_is_refused) {
    card_new();
    CHECK(layer_put_file("/r.txt", 3 * CHUNK, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    script_file_mark_t id, id2;
    uint8_t buf[CHUNK];
    uint64_t t = 1000000;
    CHECK_EQ(script_held_read_id(&h, "/r.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    // Unchanged across an idle close: read on, the same mark.
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    CHECK(!h.open);
    CHECK_EQ(script_held_read_id(&h, "/r.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);
    CHECK(!memcmp(&id2, &id, sizeof(id)));
    // Another generation (an ext4 inode freed and used again): refused.
    script_file_mark_t other = id;
    other.gen++;
    CHECK_EQ(script_held_read_id(&h, "/r.txt", 2 * CHUNK, 1, t, &other, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    CHECK(h.kind == SCRIPT_HELD_NONE);
    // Written over in place a day later, the same size: the identity stays, the time moved.
    CHECK_EQ(script_held_read_id(&h, "/r.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    script_held_release(&h);
    change("/r.txt", false, 0, "new!", 4, false, DAY_LATER);
    got = 99;
    CHECK_EQ(script_held_read_id(&h, "/r.txt", 2 * CHUNK, 1, t, &id2, buf, CHUNK, &got, &id),
             SCRIPT_HELD_FILE_CHANGED);
    CHECK_EQ(got, 0u);
    CHECK(h.kind == SCRIPT_HELD_NONE);
    // Read again from the start, it is the file as it is now.
    CHECK_EQ(script_held_read_id(&h, "/r.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK_EQ(id.ino, id2.ino);
    CHECK(id.mtime != id2.mtime);
    CHECK(!memcmp(buf, "new!", 4));
    script_held_release(&h);
    // Rewritten in place shorter, to a size still past the place (20000 bytes, one chunk read,
    // then 10000): refused, not two versions spliced.
    CHECK(layer_put_file("/s.txt", 20000, 4, 0));
    CHECK_EQ(script_held_read_id(&h, "/s.txt", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    script_held_release(&h);
    change("/s.txt", false, 10000, NULL, 0, true, DAY_LATER2);
    CHECK_EQ(script_held_read_id(&h, "/s.txt", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    CHECK(h.kind == SCRIPT_HELD_NONE);
    card_end();
}

// The end, already reached (the file closed, its place kept): a request there answers from the
// held mark without opening the file again, and still compares it.
TEST(the_end_reached_compares_the_mark) {
    card_new();
    CHECK(layer_put_file("/e.txt", CHUNK + 100, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got;
    script_file_mark_t id, id2;
    uint8_t buf[CHUNK];
    CHECK_EQ(script_held_read_id(&h, "/e.txt", 0, 1, 0, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK_EQ(script_held_read_id(&h, "/e.txt", CHUNK, 1, 0, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK_EQ(got, 100u);
    CHECK(h.ended && !h.open);
    uint32_t opens = h.opens;
    memset(&id2, 0, sizeof(id2));
    CHECK_EQ(script_held_read_id(&h, "/e.txt", CHUNK + 100, 1, 0, &id, buf, CHUNK, &got, &id2),
             FS_OK);
    CHECK_EQ(got, 0u);
    CHECK(!memcmp(&id2, &id, sizeof(id)));
    CHECK_EQ(h.opens, opens);                           // not opened again
    script_file_mark_t other = id;
    other.gen++;
    CHECK_EQ(script_held_read_id(&h, "/e.txt", CHUNK + 100, 1, 0, &other, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    script_held_release(&h);
    card_end();
}

// #1674: a new reading that begins where the last one reached the end (sos.read(path, offset)) looks
// at the file again: appended to, cut, replaced or deleted since.
TEST(a_new_reading_at_the_end_sees_the_file_as_it_is) {
    static const script_file_mark_t fresh = {.mode = SCRIPT_MARK_FRESH};
    enum { SAME, APPENDED, CUT, REPLACED, DELETED, CASES };
    for (int now = 0; now < CASES; now++) {
        card_new();
        CHECK(layer_put_file("/f.txt", 100, 3, 0));
        CHECK(layer_put_file("/other", 300, 4, 0));
        memset(&h, 0, sizeof(h));
        size_t got;
        script_file_mark_t id;
        uint8_t buf[CHUNK];
        CHECK_EQ(script_held_read_id(&h, "/f.txt", 0, 1, 0, &fresh, buf, CHUNK, &got, &id), FS_OK);
        CHECK_EQ(got, 100u);
        if (now == APPENDED) {
            change("/f.txt", true, 0, "tail", 4, false, DAY_LATER);
        } else if (now == CUT) {
            change("/f.txt", false, 50, NULL, 0, true, DAY_LATER);
        } else if (now == REPLACED || now == DELETED) {
            CHECK_EQ(fs_remove(&FS_SYSTEM, "/f.txt"), FS_OK);
            if (now == REPLACED)
                CHECK_EQ(fs_rename(&FS_SYSTEM, "/other", "/f.txt", 0), FS_OK);
        }
        // A loop's last read, which begins nothing: the end it reached, without another open.
        uint32_t opens = h.opens;
        CHECK_EQ(script_held_read_id(&h, "/f.txt", 100, 1, 0, &id, buf, CHUNK, &got, &id), FS_OK);
        CHECK_EQ(got, 0u);
        CHECK_EQ(h.opens, opens);
        got = 99;
        int r = script_held_read_id(&h, "/f.txt", 100, 1, 0, &fresh, buf, CHUNK, &got, &id);
        CHECK_EQ(r, now == DELETED ? FS_NOENT : FS_OK);
        CHECK_EQ(got, now == APPENDED ? 4u : now == REPLACED ? 200u : 0u);
        CHECK_EQ(h.opens, opens + 1);
        if (now == APPENDED)
            CHECK(!memcmp(buf, "tail", 4));
        if (now == REPLACED)
            CHECK_EQ(buf[0], layer_pattern("/other", 4, 100));
        script_held_release(&h);
        card_end();
    }
}

// The same at offset 0, for a whole read (no mark): an empty file filled, or deleted, since.
TEST(an_empty_file_read_again_is_looked_at) {
    card_new();
    CHECK(layer_put_file("/q.txt", 0, 3, 0));
    memset(&h, 0, sizeof(h));
    size_t got = 99;
    uint8_t buf[CHUNK];
    CHECK_EQ(script_held_read(&h, "/q.txt", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, 0u);
    change("/q.txt", true, 0, "job", 3, false, DAY_LATER);
    CHECK_EQ(script_held_read(&h, "/q.txt", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, 3u);
    change("/q.txt", false, 0, NULL, 0, true, DAY_LATER2);
    CHECK_EQ(script_held_read(&h, "/q.txt", 0, 1, 0, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(got, 0u);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/q.txt"), FS_OK);
    CHECK_EQ(script_held_read(&h, "/q.txt", 0, 1, 0, buf, CHUNK, &got), FS_NOENT);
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
    CHECK_EQ(script_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // open between requests
    CHECK_EQ(script_held_read(&h, "/a.bin", CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // the same handle, one hold
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    CHECK_EQ(stub_holders, 0);              // idle: closed
    CHECK_EQ(script_held_read(&h, "/a.bin", 2 * CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // opened again at its place
    CHECK_EQ(script_held_read(&h, "/a.bin", 3 * CHUNK, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK(got < CHUNK);
    CHECK_EQ(stub_holders, 0);              // the end: closed
    CHECK_EQ(script_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);
    CHECK_EQ(script_held_read(&h, "/b.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 0);              // another file: the first closed, b read to its end
    CHECK_EQ(script_held_read(&h, "/none", 0, 1, t, buf, CHUNK, &got), FS_NOENT);
    CHECK_EQ(stub_holders, 0);              // not opened: nothing held
    uint32_t used, id0 = 0;
    uint64_t r0 = 0;
    int64_t count;
    CHECK_EQ(script_held_list(&h, "/d", &r0, &id0, 1, t, buf, 256, &used, &count), FS_OK);
    CHECK(count > 0 && count < 40);
    CHECK_EQ(stub_holders, 1);              // a directory, between pages
    CHECK_EQ(script_held_read(&h, "/a.bin", 0, 1, t, buf, CHUNK, &got), FS_OK);
    CHECK_EQ(stub_holders, 1);              // the directory closed, the file opened
    CHECK_EQ(script_held_read(&h, "/a.bin", CHUNK, 2, t, buf, CHUNK, &got), SCRIPT_HELD_CARD_CHANGED);
    CHECK_EQ(stub_holders, 0);              // another card: let go
    r0 = id0 = 0;
    CHECK_EQ(script_held_list(&h, "/d", &r0, &id0, 1, t, buf, 256, &used, &count), FS_OK);
    CHECK_EQ(stub_holders, 1);
    script_held_release(&h);
    CHECK_EQ(stub_holders, 0);              // the job's end
    script_held_release(&h);
    script_held_idle(&h, t + 10 * SCRIPT_HELD_IDLE_US);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    card_end();
}

// --- deleting while listing (#990) ---------------------------------------------------------

// What happens between two pages of a listing, as core 0 sees it: the directory stays open (a
// sos.dir loop that only removes its own entries: script_held_is_child()), is closed after
// SCRIPT_HELD_IDLE_US (the script waited), or is let go by another request (a read, a nested loop).
typedef enum { KEEP, IDLE, RELEASE } between_t;

static uint64_t now_t;

static void between(between_t how) {
    now_t += 1000;
    if (how == IDLE)
        script_held_idle(&h, now_t + SCRIPT_HELD_IDLE_US);
    else if (how == RELEASE)
        script_held_release(&h);
}

// One page of `dir`: the names, up to `max`; the count.
static int page_names(const char *dir, uint64_t *resume, uint32_t *id, char (*names)[80],
                      int max, int *fr) {
    static uint8_t buf[CHUNK];
    uint32_t used;
    int64_t count;
    *fr = script_held_list(&h, dir, resume, id, 1, now_t, buf, CHUNK, &used, &count);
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
                CHECK(script_held_is_child(&h, p));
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
        script_held_release(&h);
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
        script_held_release(&h);
        card_end();
    }
}

// A directory that grows between two pages, by far more entries than it had (on ext4 its
// blocks grow several times over and the entries move): the listing goes on in the same
// directory, by its identity, and every entry that was there from the start comes once. An
// entry made since may come or not (once at most): that is the card's order. The entries are
// made by another writer behind the directory kept open (a shell, SFTP), or after it was closed
// while idle, or let go (a script's own request to make an entry: script_host.c lets go first).
TEST(a_directory_that_grows_between_pages_reads_on) {
    enum { FIRST = 300, MORE = 1200, TOTAL = FIRST + MORE };
    static const between_t hows[] = {KEEP, IDLE, RELEASE};
    for (int w = 0; w < 3; w++) {
        card_new();
        make_entries("/d", FIRST, 0);
        memset(&h, 0, sizeof(h));
        now_t = 1000000;
        static bool seen[TOTAL];
        memset(seen, 0, sizeof(seen));
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        int n = page_names("/d", &resume, &id, names, 300, &fr);
        CHECK(n > 10 && n < FIRST);
        CHECK(h.open);
        uint32_t first_id = id;
        int got = 0;
        for (int i = 0; i < n; i++, got++) {
            int k = index_of(names[i]);
            CHECK(k >= 0 && k < FIRST && !seen[k]);
            if (k >= 0 && k < FIRST)
                seen[k] = true;
        }
        fs_stat_t before, after;
        CHECK_EQ(fs_stat(&FS_SYSTEM, "/d", &before), FS_OK);
        for (int i = FIRST; i < TOTAL; i++) {
            char p[96];
            snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
            CHECK(layer_put_file(p, 0, (uint32_t)i, 0));
        }
        CHECK_EQ(fs_stat(&FS_SYSTEM, "/d", &after), FS_OK);
        CHECK(after.size > before.size);                // it did grow
        CHECK_EQ(layer_entries("/d"), TOTAL);
        if (hows[w] == KEEP)
            CHECK(h.open);                              // behind its back: still held open
        between(hows[w]);
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0)
            for (int i = 0; i < n; i++, got++) {
                int k = index_of(names[i]);
                CHECK(k >= 0 && k < TOTAL && !seen[k]);
                if (k >= 0 && k < TOTAL)
                    seen[k] = true;
            }
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(id, first_id);
        int firsts = 0;
        for (int k = 0; k < FIRST; k++)
            firsts += seen[k];
        CHECK_EQ(firsts, FIRST);
        CHECK(got >= FIRST && got <= TOTAL);
        CHECK(h.kind == SCRIPT_HELD_DIR && h.ended && !h.open);
        script_held_release(&h);
        CHECK_EQ(stub_holders, 0);
        card_end();
    }
}

// A directory that can't be read past some entry (the card's FS_CORRUPT on every read from
// there) is raised, not retried without end. Closed while idle and opened again for the page,
// it isn't "kept": opened once, the error raised. Kept open from the last page: the entries
// before the damage come, then it is opened again by place once (FatFs read another writer's
// growth as damage; script_held.c still asks) and the error is raised. Nothing is held after.
TEST(a_damaged_directory_is_raised_after_at_most_one_reopen) {
    for (int idle = 0; idle < 2; idle++) {
        card_new();
        make_entries("/d", 400, 0);
        memset(&h, 0, sizeof(h));
        now_t = 1000000;
        static char names[300][80];
        uint64_t resume = 0;
        uint32_t id = 0;
        int fr;
        int first = page_names("/d", &resume, &id, names, 300, &fr);
        CHECK(first > 40);
        CHECK(h.open && h.has_carry);
        fs_mem_fail_from(FS_MEM_READDIR, 20, FS_CORRUPT);       // within the next page
        if (idle)
            between(IDLE);
        uint32_t opens = h.opens;
        int n, pages = 0, came = 0;
        while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0) {
            pages++;                                    // kept: what came before the damage
            came += n;
        }
        CHECK_EQ(n, -1);
        CHECK_EQ(fr, FS_CORRUPT);
        CHECK_EQ(pages, idle ? 0 : 1);
        if (!idle)
            CHECK_EQ(came, 20);                         // the carry and the 19 read after it
        CHECK_EQ(h.opens, opens + 1);                   // idle: the page's open; kept: by place
        CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
        CHECK_EQ(stub_holders, 0);
        fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
        script_held_release(&h);
        card_end();
    }
}

// A place the card refuses (FS_INVAL from its seek: not one it gave, which only a damaged
// iterator on core 1 could send; ext4 takes any value, so the refusal is set here) ends the
// listing cleanly, as a place past the end does: FS_OK and nothing, not "invalid name", and
// nothing left open. A listing from the place afterwards goes on as before.
TEST(a_place_that_is_no_place_ends_the_listing) {
    card_new();
    make_entries("/d", 400, 0);
    memset(&h, 0, sizeof(h));
    now_t = 1000000;
    static char names[300][80], next[300][80];
    uint64_t resume = 0;
    uint32_t id = 0;
    int fr;
    int n = page_names("/d", &resume, &id, names, 300, &fr);
    CHECK(n > 0 && n < 400);
    script_held_release(&h);
    // Where the listing goes on from the place: read once first, for the judge below.
    static char expect[300][80];
    {
        uint64_t r = resume;
        uint32_t i2 = id;
        CHECK(page_names("/d", &r, &i2, expect, 300, &fr) > 0);
        script_held_release(&h);
    }
    for (int i = 0; i < 2; i++) {
        uint64_t r = resume + (uint64_t)i;
        uint32_t i2 = id;
        fs_mem_fail(FS_MEM_DIR_SEEK, 1, FS_INVAL);
        CHECK_EQ(page_names("/d", &r, &i2, next, 300, &fr), 0);
        CHECK_EQ(fr, FS_OK);
        CHECK_EQ(r, resume + (uint64_t)i);              // the place stays as it was
        CHECK_EQ(i2, id);
        CHECK(h.kind == SCRIPT_HELD_DIR && h.ended && !h.open);
        CHECK_EQ(stub_holders, 0);                      // nothing held
        script_held_release(&h);
    }
    // Any other failure of the seek is raised.
    uint64_t r = resume;
    uint32_t i2 = id;
    fs_mem_fail(FS_MEM_DIR_SEEK, 1, FS_IO);
    CHECK_EQ(page_names("/d", &r, &i2, next, 300, &fr), -1);
    CHECK_EQ(fr, FS_IO);
    CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
    CHECK_EQ(stub_holders, 0);
    int more = page_names("/d", &r, &i2, next, 300, &fr);
    CHECK(more > 0);
    CHECK_EQ(fr, FS_OK);
    CHECK(!strcmp(next[0], expect[0]));                 // on from the entry at the place
    for (int i = 0; i < n && i < 300; i++)              // none of the first page again
        CHECK(strcmp(next[0], names[i]) != 0);
    script_held_release(&h);
    card_end();
}

// The entry read for the next page (the carry) removed before that page: it doesn't come, and
// is dropped from the open directory; removing another entry (one of the first page) keeps the
// carry.
TEST(a_removed_carry_doesnt_come) {
    for (int other = 0; other < 2; other++) {
        card_new();
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
        for (int i = 0; i < 40; i++) {
            char p[96];
            snprintf(p, sizeof(p), "/d/entry-%04d", i);
            CHECK(layer_put_file(p, 1, (uint32_t)i, 0));
        }
        memset(&h, 0, sizeof(h));
        static uint8_t small[256];
        uint64_t resume = 0;
        uint32_t id = 0, used;
        int64_t count;
        CHECK_EQ(script_held_list(&h, "/d", &resume, &id, 1, now_t, small, sizeof(small), &used,
                               &count), FS_OK);
        CHECK(h.has_carry);
        char gone[300], p[320];
        snprintf(gone, sizeof(gone), "%s", other ? (const char *)small + 5 : h.carry.name);
        snprintf(p, sizeof(p), "/d/%s", gone);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
        script_held_removed(&h, p);
        CHECK(h.open);
        CHECK_EQ(h.has_carry, other == 1);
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
        CHECK_EQ(got, other ? 40 : 39);                 // every other entry, once
        CHECK(!came);
        script_held_release(&h);
        card_end();
    }
}

// A name is its bytes (#1380): removing a look-alike of the carry between pages (another case,
// a trailing dot, a non-ASCII letter for an ASCII one) keeps the carry, and every entry comes
// once. Each base name has its three look-alikes on the card; the listing goes a small page at a
// time until the carry is a base name, then the script removes the carry's look-alikes.
#define LOOKS 4
static void look_alike(char *out, size_t cap, int i, int form) {
    switch (form) {
    case 0: snprintf(out, cap, "entry-%04d", i); break;
    case 1: snprintf(out, cap, "ENTRY-%04d", i); break;
    case 2: snprintf(out, cap, "entry-%04d.", i); break;
    default: snprintf(out, cap, "\xd0\xb5ntry-%04d", i); break;  // Cyrillic ie (U+0435) for e
    }
}

TEST(removing_a_look_alike_of_the_carry_keeps_it) {
    enum { BASES = 40, ALL = BASES * LOOKS };
    card_new();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    static char all[ALL][32];
    for (int i = 0; i < BASES; i++)
        for (int f = 0; f < LOOKS; f++) {
            char p[64];
            look_alike(all[i * LOOKS + f], sizeof(all[0]), i, f);
            snprintf(p, sizeof(p), "/d/%.31s", all[i * LOOKS + f]);
            CHECK(layer_put_file(p, 1, (uint32_t)(i * LOOKS + f), 0));
        }
    memset(&h, 0, sizeof(h));
    now_t = 1000000;
    static int came[ALL];
    static bool removed[ALL];
    memset(came, 0, sizeof(came));
    memset(removed, 0, sizeof(removed));
    uint64_t resume = 0;
    uint32_t id = 0, used;
    int64_t count;
    static uint8_t small[256];
    int base = -1;
    // Small pages until the carry is a base name ("entry-NNNN").
    while (base < 0) {
        CHECK_EQ(script_held_list(&h, "/d", &resume, &id, 1, now_t, small, sizeof(small), &used,
                               &count), FS_OK);
        if (count == 0)
            break;
        const uint8_t *q = small;
        for (int64_t k = 0; k < count; k++) {
            const char *name = (const char *)q + 5;
            for (int j = 0; j < ALL; j++)
                came[j] += !strcmp(all[j], name);
            q += 5 + strlen(name) + 1;
        }
        int i;
        char tail;
        if (h.has_carry && strlen(h.carry.name) == 10 &&
            sscanf(h.carry.name, "entry-%4d%c", &i, &tail) == 1)
            base = i;
    }
    CHECK(base >= 0);
    if (base < 0) {
        script_held_release(&h);
        return;
    }
    char carry[sizeof(h.carry.name)];
    memcpy(carry, h.carry.name, sizeof(carry));
    for (int f = 1; f < LOOKS; f++) {                   // ENTRY-NNNN, entry-NNNN., еntry-NNNN
        char p[64];
        snprintf(p, sizeof(p), "/d/%.31s", all[base * LOOKS + f]);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
        script_held_removed(&h, p);
        removed[base * LOOKS + f] = true;
        CHECK(h.open);
        CHECK(h.has_carry && !strcmp(h.carry.name, carry));     // kept
    }
    static char names[300][80];
    int n, fr;
    while ((n = page_names("/d", &resume, &id, names, 300, &fr)) > 0)
        for (int k = 0; k < n; k++) {
            int j = 0;
            while (j < ALL && strcmp(all[j], names[k]))
                j++;
            CHECK(j < ALL);
            if (j < ALL) {
                CHECK(!removed[j] || came[j] == 0);     // a removed name: not after its removal
                came[j]++;
            }
        }
    CHECK_EQ(fr, FS_OK);
    CHECK_EQ(came[base * LOOKS], 1);                    // the carry came
    for (int j = 0; j < ALL; j++)
        CHECK(came[j] == 1 || (removed[j] && came[j] == 0));   // every entry, once
    script_held_release(&h);
    card_end();
}

// A directory removed and made again between pages (another inode) isn't read on:
// SCRIPT_HELD_FILE_CHANGED, nothing held.
TEST(a_replaced_directory_is_refused) {
    card_new();
    make_entries("/d", 200, 0);
    memset(&h, 0, sizeof(h));
    static char names[300][80];
    uint64_t resume = 0;
    uint32_t id = 0;
    int fr;
    CHECK(page_names("/d", &resume, &id, names, 300, &fr) > 0);
    script_held_release(&h);                               // another request
    for (int i = 0; i < 200; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/d/entry-with-a-long-name-%04d.txt", i);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/d"), FS_OK);
    CHECK(layer_put_file("/filler", 256 * 1024, 4, 0));   // takes the freed inode
    make_entries("/d", 200, 0);
    fs_dir_t d;
    fs_id_t did = {0, 0};
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, "/d"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &did), FS_OK);
    CHECK(did.ino != id);                               // another inode
    fs_closedir(&d);
    uint64_t r = resume;
    uint32_t i2 = id;
    CHECK_EQ(page_names("/d", &r, &i2, names, 300, &fr), -1);
    CHECK_EQ(fr, SCRIPT_HELD_FILE_CHANGED);
    CHECK(h.kind == SCRIPT_HELD_NONE && !h.open);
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
    script_held_release(&h);
    card_end();
}

TEST(a_child_of_the_held_directory) {
    memset(&h, 0, sizeof(h));
    CHECK(!script_held_is_child(&h, "/d/x"));              // nothing held
    h.kind = SCRIPT_HELD_DIR;
    strcpy(h.path, "/d");
    CHECK(script_held_is_child(&h, "/d/x"));
    CHECK(!script_held_is_child(&h, "/d"));                // itself
    CHECK(!script_held_is_child(&h, "/d/x/y"));            // deeper
    CHECK(!script_held_is_child(&h, "/dx/y"));
    CHECK(!script_held_is_child(&h, "/x"));
    strcpy(h.path, "/");
    CHECK(script_held_is_child(&h, "/x"));
    CHECK(!script_held_is_child(&h, "/"));
    h.kind = SCRIPT_HELD_FILE;
    CHECK(!script_held_is_child(&h, "/x"));
    memset(&h, 0, sizeof(h));
}

// A read to run (h.run: the script's own file, permissions.md §4) is opened to run: the file needs
// x for the script's user, root too needs an x bit; an unmarked one is FS_NOEXEC and nothing is
// held. Marked, then unmarked, given away or re-marked while closed between two chunks: the mark
// (owner, mode) differs, and the next chunk is refused. A plain read has no such test.
TEST(a_read_to_run_needs_the_file_marked_and_sees_it_change) {
    card_new();
    CHECK(layer_put_file("/r.lua", 6000, 5, 0));
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/r.lua", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/r.lua", 0644), FS_OK);
    memset(&h, 0, sizeof(h));
    size_t got;
    uint8_t buf[CHUNK];
    script_file_mark_t id, id2;
    uint64_t t = 1000000;
    // Read to run, not marked: refused with the layer's word, nothing held; read as data, fine.
    h.run = true;
    CHECK_EQ(script_held_read_id(&h, "/r.lua", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_NOEXEC);
    CHECK(h.kind == SCRIPT_HELD_NONE);
    h.run = false;
    CHECK_EQ(script_held_read_id(&h, "/r.lua", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    script_held_release(&h);
    // Marked for others, and nobody (the default) runs it; the mark carries its owner and mode.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/r.lua", 0755), FS_OK);
    h.run = true;
    CHECK_EQ(script_held_read_id(&h, "/r.lua", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    CHECK_EQ(got, (size_t)CHUNK);
    CHECK_EQ(id.mode, SCRIPT_MARK_MODE | 0755u);
    CHECK_EQ(id.owner, FS_UID_NOBODY | ((uint32_t)FS_UID_NOBODY << 16));
    // The next chunk of the same read: the same mark.
    CHECK_EQ(script_held_read_id(&h, "/r.lua", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2), FS_OK);
    CHECK(!memcmp(&id, &id2, sizeof(id)));
    // Idle, and re-marked meanwhile (its owner can still run it): another mark, refused.
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/r.lua", 0700), FS_OK);
    CHECK_EQ(script_held_read_id(&h, "/r.lua", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    // Given away and closed to others: the open itself is refused.
    script_held_release(&h);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/r.lua", 1000, 1000), FS_OK);
    CHECK_EQ(script_held_read_id(&h, "/r.lua", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_ACCES);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/r.lua", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    // Given away: another owner, the same mode.
    script_held_release(&h);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/r.lua", 0755), FS_OK);
    CHECK_EQ(script_held_read_id(&h, "/r.lua", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    script_held_idle(&h, t + SCRIPT_HELD_IDLE_US);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/r.lua", 1000, 1000), FS_OK);
    CHECK_EQ(script_held_read_id(&h, "/r.lua", CHUNK, 1, t, &id, buf, CHUNK, &got, &id2),
             SCRIPT_HELD_FILE_CHANGED);
    // A handle opened for data is opened again to run: a read that runs is never served from it.
    script_held_release(&h);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/r.lua", 0644), FS_OK);
    h.run = false;
    CHECK_EQ(script_held_read_id(&h, "/r.lua", 0, 1, t, NULL, buf, CHUNK, &got, &id), FS_OK);
    h.run = true;
    CHECK_EQ(script_held_read_id(&h, "/r.lua", CHUNK, 1, t, NULL, buf, CHUNK, &got, &id), FS_NOEXEC);
    script_held_release(&h);
    card_end();
}

TEST_MAIN(
    RUN(a_read_to_run_needs_the_file_marked_and_sees_it_change);
    RUN(an_open_handle_holds_the_files);
    RUN(identity_refuses_a_replaced_or_cut_file);
    RUN(a_file_rewritten_in_place_is_refused);
    RUN(the_end_reached_compares_the_mark);
    RUN(a_new_reading_at_the_end_sees_the_file_as_it_is);
    RUN(an_empty_file_read_again_is_looked_at);
    RUN(a_file_is_opened_once_and_read_whole);
    RUN(root_takes_a_held_file);
    RUN(a_held_file_cant_be_replaced_and_a_card_change_refuses);
    RUN(a_directory_is_opened_once_and_each_entry_comes_once);
    RUN(an_idle_handle_is_closed_and_reopened_at_its_place);
    RUN(deleting_each_entry_given_skips_none);
    RUN(deleting_entries_not_given_yet_skips_no_other);
    RUN(a_removed_carry_doesnt_come);
    RUN(removing_a_look_alike_of_the_carry_keeps_it);
    RUN(a_replaced_directory_is_refused);
    RUN(two_listings_in_turn_keep_their_places);
    RUN(a_child_of_the_held_directory);
    RUN(a_directory_that_grows_between_pages_reads_on);
    RUN(a_damaged_directory_is_raised_after_at_most_one_reopen);
    RUN(a_place_that_is_no_place_ends_the_listing);
)
