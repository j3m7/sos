// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/fs/fs_table.c, the file layer's open-file table (docs/design/ext4.md §4.3, §10): readers
// share a file and a writer excludes them, the table fills at 16 files, readers give way to the
// log (stand aside, or are revoked), a remove or rename waits for readers that still read, and a
// reset outdates every ticket. Each test starts from a reset table.

#include <stdbool.h>
#include <stdint.h>

#include "fs/fs_table.h"

#include "test.h"

static fs_key_t key(uint32_t n) {
    return (fs_key_t){ .hi = n >> 16, .lo = n * 32u };
}

static const fs_key_t LOG = { .hi = 7, .lo = 64 };

TEST(readers_share) {
    fs_table_reset();
    fs_ticket_t a, b, c;
    CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, false, &b), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, false, &c), FS_TABLE_OK);
    CHECK_EQ(fs_table_in_use(), 1);
    CHECK_EQ(a.slot, b.slot);
    CHECK(fs_table_busy(LOG));
    fs_table_close(&a);
    fs_table_close(&b);
    CHECK(fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 1);
    fs_table_close(&c);
    CHECK(!fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 0);
}

// Keys equal in one half only are other files.
TEST(keys_compare_whole) {
    fs_table_reset();
    fs_ticket_t a, b, c;
    CHECK_EQ(fs_table_open((fs_key_t){ 1, 2 }, true, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_open((fs_key_t){ 1, 3 }, true, &b), FS_TABLE_OK);
    CHECK_EQ(fs_table_open((fs_key_t){ 2, 2 }, true, &c), FS_TABLE_OK);
    CHECK_EQ(fs_table_in_use(), 3);
    CHECK(!fs_table_busy((fs_key_t){ 2, 3 }));
}

TEST(writer_excludes) {
    fs_table_reset();
    fs_ticket_t w, other;
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    CHECK(w.write && w.held);
    CHECK_EQ(fs_table_open(LOG, true, &other), FS_TABLE_BUSY);
    CHECK(!other.held);
    CHECK_EQ(fs_table_open(LOG, false, &other), FS_TABLE_BUSY);
    CHECK(!other.held);
    CHECK(fs_table_busy(LOG));
    fs_table_close(&w);
    CHECK(!w.held);
    CHECK_EQ(fs_table_in_use(), 0);
    CHECK_EQ(fs_table_open(LOG, false, &other), FS_TABLE_OK);
    fs_table_close(&other);
}

TEST(reader_blocks_writer) {
    fs_table_reset();
    fs_ticket_t r, w;
    CHECK_EQ(fs_table_open(LOG, false, &r), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_BUSY);
    fs_table_close(&r);
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    fs_table_close(&w);
}

// A close of a ticket not held (closed already, never opened, a refused open's) is harmless.
TEST(close_not_held) {
    fs_table_reset();
    fs_ticket_t a, b, zero = { 0 };
    CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, false, &b), FS_TABLE_OK);
    fs_table_close(&a);
    fs_table_close(&a);
    fs_table_close(&zero);
    CHECK(fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 1);
    fs_table_close(&b);
    CHECK_EQ(fs_table_in_use(), 0);
}

TEST(full_at_17_files) {
    fs_table_reset();
    fs_ticket_t t[FS_TABLE_ENTRIES], more;
    for (unsigned i = 0; i < FS_TABLE_ENTRIES; i++)
        CHECK_EQ(fs_table_open(key(i), i % 2 == 0, &t[i]), FS_TABLE_OK);
    CHECK_EQ(fs_table_in_use(), FS_TABLE_ENTRIES);
    CHECK_EQ(fs_table_open(key(100), false, &more), FS_TABLE_FULL);
    CHECK(!more.held);
    CHECK_EQ(fs_table_open(key(100), true, &more), FS_TABLE_FULL);
    // A file already in the table still takes readers: they share its entry.
    CHECK_EQ(fs_table_open(key(1), false, &more), FS_TABLE_OK);
    fs_table_close(&more);
    // Its conflicts are still BUSY, not FULL.
    CHECK_EQ(fs_table_open(key(0), false, &more), FS_TABLE_BUSY);
    // One file closed: room for the 17th.
    fs_table_close(&t[5]);
    CHECK_EQ(fs_table_in_use(), FS_TABLE_ENTRIES - 1);
    CHECK_EQ(fs_table_open(key(100), false, &more), FS_TABLE_OK);
    CHECK_EQ(more.slot, t[5].slot);
    CHECK_EQ(fs_table_in_use(), FS_TABLE_ENTRIES);
    CHECK_EQ(fs_table_open(key(5), false, &t[5]), FS_TABLE_FULL);
}

// An append: the readers stand aside, read on, and aren't revoked; the writer may open, and a
// remove is still refused, since they read the file.
TEST(yield_append) {
    fs_table_reset();
    fs_ticket_t a, b, w;
    CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, false, &b), FS_TABLE_OK);
    CHECK(!fs_table_aside(&a));
    CHECK_EQ(fs_table_yield(LOG, false), 2);
    CHECK(fs_table_aside(&a) && fs_table_aside(&b));
    CHECK(!fs_table_revoked(&a) && !fs_table_revoked(&b));
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    CHECK(!fs_table_aside(&w) && !fs_table_revoked(&w));
    fs_table_close(&w);
    CHECK(fs_table_busy(LOG));
    // A second append changes no reader: they stood aside already.
    CHECK_EQ(fs_table_yield(LOG, false), 0);
    fs_table_close(&a);
    CHECK(fs_table_busy(LOG));
    fs_table_close(&b);
    CHECK(!fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 0);
}

// A rotation: the readers are revoked, a remove or rename may go ahead, and their closes free
// the entry.
TEST(yield_revoke) {
    fs_table_reset();
    fs_ticket_t a, b, w;
    CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, false, &b), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, true), 2);
    CHECK(fs_table_aside(&a) && fs_table_revoked(&a));
    CHECK(fs_table_revoked(&b));
    CHECK(!fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 1);
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    CHECK(fs_table_busy(LOG));
    fs_table_close(&w);
    fs_table_close(&a);
    CHECK_EQ(fs_table_in_use(), 1);
    fs_table_close(&b);
    CHECK_EQ(fs_table_in_use(), 0);
}

// A reader that yields blocks no one: a writer's open revokes it, and so does a remove that goes
// ahead. The file's other readers are untouched, and still block.
TEST(yielding_readers) {
    fs_table_reset();
    fs_ticket_t y, y2, r, w;
    CHECK_EQ(fs_table_open_yielding(LOG, &y, FS_TABLE_ENTRIES), FS_TABLE_OK);
    CHECK(!fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 1);
    CHECK_EQ(fs_table_open(LOG, false, &r), FS_TABLE_OK);
    CHECK_EQ(y.slot, r.slot);
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_BUSY);
    CHECK(!fs_table_revoked(&y));                       // a refused writer revokes no one
    CHECK_EQ(fs_table_yield(LOG, false), 1);            // an append to a log: r alone
    CHECK(!fs_table_aside(&y) && !fs_table_revoked(&y));
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    CHECK(fs_table_revoked(&y) && !fs_table_revoked(&r));
    CHECK_EQ(fs_table_open_yielding(LOG, &y2, FS_TABLE_ENTRIES), FS_TABLE_BUSY);
    CHECK(!y2.held);
    fs_table_close(&w);
    fs_table_close(&r);
    CHECK_EQ(fs_table_open_yielding(LOG, &y2, FS_TABLE_ENTRIES), FS_TABLE_OK);
    CHECK(!fs_table_revoked(&y2) && fs_table_revoked(&y));
    fs_table_give_way(LOG);
    CHECK(fs_table_revoked(&y2));
    fs_table_close(&y);
    CHECK_EQ(fs_table_in_use(), 1);                     // its entry stays until the last closes
    fs_table_close(&y2);
    CHECK_EQ(fs_table_in_use(), 0);
    // A rotation takes them with the others, and a new file finds the entry clean.
    CHECK_EQ(fs_table_open_yielding(LOG, &y, FS_TABLE_ENTRIES), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(LOG, false, &r), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, true), 2);
    CHECK(fs_table_revoked(&y) && fs_table_revoked(&r));
    fs_table_close(&r);
    fs_table_close(&y);
    CHECK_EQ(fs_table_in_use(), 0);
    CHECK_EQ(fs_table_open_yielding(LOG, &y, 0), FS_TABLE_FULL);
    fs_table_give_way(key(3));                          // not in the table
}

// An append, then a rotation: the readers that stood aside are revoked as well.
TEST(yield_aside_then_revoke) {
    fs_table_reset();
    fs_ticket_t a, b;
    CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, false), 1);
    CHECK_EQ(fs_table_open(LOG, false, &b), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, true), 2);
    CHECK(fs_table_revoked(&a) && fs_table_revoked(&b));
    CHECK(!fs_table_busy(LOG));
    // Revoked already: a second revoke changes no one.
    CHECK_EQ(fs_table_yield(LOG, true), 0);
    fs_table_close(&b);
    fs_table_close(&a);
    CHECK_EQ(fs_table_in_use(), 0);
}

// A writer open over a yield keeps its place: only readers give way.
TEST(yield_leaves_writer) {
    fs_table_reset();
    fs_ticket_t w, r;
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, true), 0);
    CHECK(fs_table_busy(LOG));
    CHECK(!fs_table_revoked(&w));
    CHECK_EQ(fs_table_open(LOG, false, &r), FS_TABLE_BUSY);
    fs_table_close(&w);
    CHECK_EQ(fs_table_in_use(), 0);
}

TEST(yield_unknown_key) {
    fs_table_reset();
    fs_ticket_t r;
    CHECK_EQ(fs_table_open(LOG, false, &r), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(key(3), true), 0);
    CHECK(!fs_table_aside(&r));
    CHECK_EQ(fs_table_in_use(), 1);
}

// A reader that opens after a yield is an ordinary reader: it blocks the next writer, until the
// next yield.
TEST(reader_after_yield) {
    fs_table_reset();
    fs_ticket_t old, late, w;
    CHECK_EQ(fs_table_open(LOG, false, &old), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, false), 1);
    CHECK_EQ(fs_table_open(LOG, false, &late), FS_TABLE_OK);
    CHECK(!fs_table_aside(&late));
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_BUSY);
    // Closing the late reader takes it off the blocking count, not the aside one.
    fs_table_close(&late);
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    fs_table_close(&w);
    CHECK(fs_table_busy(LOG));
    fs_table_close(&old);
    CHECK(!fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 0);
}

// A key can come back: a file made after a rotation with the rotated file's (as FatFs's keys,
// entry places, did): readers of the new file are its own, while the old file's revoked readers
// are still open.
TEST(identity_reused_after_revoke) {
    fs_table_reset();
    fs_ticket_t old, fresh, w;
    CHECK_EQ(fs_table_open(LOG, false, &old), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(LOG, true), 1);
    CHECK_EQ(fs_table_open(LOG, false, &fresh), FS_TABLE_OK);
    CHECK(!fs_table_revoked(&fresh));
    CHECK(fs_table_busy(LOG));
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_BUSY);
    fs_table_close(&fresh);
    CHECK(!fs_table_busy(LOG));
    CHECK(fs_table_revoked(&old));
    fs_table_close(&old);
    CHECK_EQ(fs_table_in_use(), 0);
}

// A reader open across many appends, and rotations of a file it doesn't read: it stays aside and
// never reads as revoked. The counts stay right throughout.
TEST(many_yields) {
    fs_table_reset();
    fs_ticket_t reader, other, w;
    CHECK_EQ(fs_table_open(LOG, false, &reader), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(key(9), false, &other), FS_TABLE_OK);
    for (unsigned i = 0; i < 300000; i++) {
        fs_table_yield(LOG, false);
        fs_table_yield(key(9), true);
        if (i % 1000 == 0) {
            CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
            fs_table_close(&w);
        }
    }
    CHECK(fs_table_aside(&reader));
    CHECK(!fs_table_revoked(&reader));
    CHECK(fs_table_revoked(&other));
    CHECK(fs_table_busy(LOG));
    CHECK(!fs_table_busy(key(9)));
    fs_table_close(&reader);
    fs_table_close(&other);
    CHECK_EQ(fs_table_in_use(), 0);
}

// 65536 yields, after which a uint16_t generation would be the first reader's again: it stays
// aside, and a reader opened then blocks until the next yield.
TEST(generations_wide) {
    fs_table_reset();
    fs_ticket_t first, mid, w;
    CHECK_EQ(fs_table_open(LOG, false, &first), FS_TABLE_OK);
    for (unsigned i = 0; i < 65536; i++)
        fs_table_yield(LOG, false);
    CHECK(fs_table_aside(&first));
    CHECK_EQ(fs_table_open(LOG, false, &mid), FS_TABLE_OK);
    CHECK(!fs_table_aside(&mid));
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_BUSY);
    CHECK_EQ(fs_table_yield(LOG, false), 1);
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    fs_table_close(&w);
    fs_table_close(&mid);
    fs_table_close(&first);
    CHECK_EQ(fs_table_in_use(), 0);
}

// One reader taken by itself (fs_table_take()): the others read on, and the counts come out whatever
// a log's yield, a second take or a reset does before it closes.
TEST(one_reader_taken) {
    for (int how = 0; how < 5; how++) {
        fs_table_reset();
        fs_ticket_t a, b, w;
        CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
        CHECK_EQ(fs_table_open(LOG, false, &b), FS_TABLE_OK);
        if (how == 1)
            CHECK_EQ(fs_table_yield(LOG, false), 2);    // both stood aside first
        CHECK_EQ(fs_table_readers(LOG), 2);
        fs_table_take(&a);
        fs_table_take(&a);
        CHECK(fs_table_revoked(&a) && !fs_table_revoked(&b));
        CHECK_EQ(fs_table_readers(LOG), 1);
        CHECK(fs_table_busy(LOG));
        if (how == 2)
            CHECK_EQ(fs_table_yield(LOG, false), 1);    // only b
        if (how == 3)
            CHECK_EQ(fs_table_yield(LOG, true), 1);
        if (how == 4) {
            fs_table_reset();
            CHECK_EQ(fs_table_open(LOG, false, &w), FS_TABLE_OK);   // takes the old slot
            fs_table_take(&b);                          // outdated: nothing
            fs_table_close(&a);
            fs_table_close(&b);
            CHECK_EQ(fs_table_readers(LOG), 1);
            fs_table_close(&w);
            CHECK_EQ(fs_table_in_use(), 0);
            continue;
        }
        fs_table_close(&b);
        CHECK(!fs_table_busy(LOG));
        CHECK_EQ(fs_table_in_use(), 1);                 // a still holds its entry
        CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
        CHECK(fs_table_written(LOG));
        fs_table_take(&w);                              // not a reader
        CHECK(!fs_table_revoked(&w));
        fs_table_close(&a);
        CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_BUSY);
        fs_table_close(&w);
        CHECK_EQ(fs_table_in_use(), 0);
        CHECK_EQ(fs_table_open(LOG, false, &a), FS_TABLE_OK);
        CHECK(!fs_table_revoked(&a));
        fs_table_close(&a);
    }
}

// The card changed: the table is empty, and tickets from before do nothing when closed or asked
// about, even once their slots hold new files.
TEST(reset_outdates_tickets) {
    fs_table_reset();
    fs_ticket_t r, w, revoked, now;
    CHECK_EQ(fs_table_open(LOG, false, &r), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(key(1), true, &w), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(key(2), false, &revoked), FS_TABLE_OK);
    CHECK_EQ(fs_table_yield(key(2), true), 1);
    fs_table_reset();
    CHECK_EQ(fs_table_in_use(), 0);
    CHECK(!fs_table_busy(LOG) && !fs_table_busy(key(1)));
    CHECK(!fs_table_revoked(&revoked) && !fs_table_aside(&revoked));
    // The new card's files take the old slots.
    CHECK_EQ(fs_table_open(LOG, false, &now), FS_TABLE_OK);
    CHECK_EQ(now.slot, r.slot);
    fs_table_close(&r);
    fs_table_close(&w);
    fs_table_close(&revoked);
    CHECK(fs_table_busy(LOG));
    CHECK_EQ(fs_table_in_use(), 1);
    fs_ticket_t w2;
    CHECK_EQ(fs_table_open(LOG, true, &w2), FS_TABLE_BUSY);
    fs_table_close(&now);
    CHECK_EQ(fs_table_in_use(), 0);
}

// A file's readers are limited only by their count's width: the open past it is refused, and
// a yield merging the kinds can't overflow.
TEST(reader_count_limit) {
    fs_table_reset();
    fs_ticket_t t, w;
    unsigned opened = 0;
    for (unsigned i = 0; i < 40000; i++)
        opened += fs_table_open(LOG, false, &t) == FS_TABLE_OK;
    CHECK_EQ(opened, 40000);
    CHECK_EQ(fs_table_yield(LOG, false), 40000);
    unsigned more = 0;
    while (fs_table_open(LOG, false, &t) == FS_TABLE_OK)
        more++;
    CHECK_EQ(40000 + more, UINT16_MAX);
    CHECK_EQ(fs_table_open(LOG, false, &t), FS_TABLE_FULL);
    CHECK_EQ(fs_table_yield(LOG, true), UINT16_MAX);
    CHECK(!fs_table_busy(LOG));
    CHECK_EQ(fs_table_open(LOG, true, &w), FS_TABLE_OK);
    fs_table_close(&w);
    fs_table_reset();
}

TEST(in_use) {
    fs_table_reset();
    fs_ticket_t a, b, c, d;
    CHECK_EQ(fs_table_in_use(), 0);
    CHECK_EQ(fs_table_open(key(1), false, &a), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(key(1), false, &b), FS_TABLE_OK);
    CHECK_EQ(fs_table_open(key(2), true, &c), FS_TABLE_OK);
    CHECK_EQ(fs_table_in_use(), 2);
    CHECK_EQ(fs_table_open(key(2), false, &d), FS_TABLE_BUSY);
    CHECK_EQ(fs_table_in_use(), 2);
    fs_table_close(&c);
    CHECK_EQ(fs_table_in_use(), 1);
    fs_table_close(&a);
    fs_table_close(&b);
    CHECK_EQ(fs_table_in_use(), 0);
}

TEST_MAIN(
    RUN(readers_share);
    RUN(keys_compare_whole);
    RUN(writer_excludes);
    RUN(reader_blocks_writer);
    RUN(close_not_held);
    RUN(full_at_17_files);
    RUN(yield_append);
    RUN(yield_revoke);
    RUN(yielding_readers);
    RUN(yield_aside_then_revoke);
    RUN(yield_leaves_writer);
    RUN(yield_unknown_key);
    RUN(reader_after_yield);
    RUN(identity_reused_after_revoke);
    RUN(many_yields);
    RUN(generations_wide);
    RUN(one_reader_taken);
    RUN(reset_outdates_tickets);
    RUN(reader_count_limit);
    RUN(in_use);
)
