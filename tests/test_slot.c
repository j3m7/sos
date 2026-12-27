// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/slot.c: the slot an image runs from, out of the QMI's ATRANS0. The values are those
// read on dev-3 (docs/design/ota.md §10).

#include <string.h>

#include "test.h"

#include "core/slot.h"

#define MB (1024u * 1024u)
#if defined(SOS_SLOTS_4MB)
#define FLASH (4 * MB)
#else
#define FLASH (16 * MB)
#endif
#define MAPS(offset) ((SLOT_SIZE / 4096) << 16 | (offset) / 4096)      // ATRANS0 for a slot

TEST(which_slot) {
    CHECK_EQ(slot_of(0x04000000), SLOT_NONE);           // no partition table
    CHECK_EQ(slot_of(MAPS(SLOT_A_OFFSET)), SLOT_A);
    CHECK_EQ(slot_of(MAPS(SLOT_B_OFFSET)), SLOT_B);
    CHECK_EQ(slot_of(0x04000400), SLOT_OTHER);
    CHECK_EQ(slot_of(0x04000001), SLOT_OTHER);
    CHECK_EQ(slot_of(0x0000f000 | SLOT_A_OFFSET / 4096), SLOT_A);              // bits 12 to 15 aren't the offset's
}

TEST(how_far) {
    CHECK_EQ(slot_readable(0x04000000, 4 * MB), 4 * MB);
    CHECK_EQ(slot_readable(0x04000000, 16 * MB), 16 * MB);  // the other registers map the rest
    CHECK_EQ(slot_readable(MAPS(SLOT_A_OFFSET), FLASH), SLOT_SIZE);
    CHECK_EQ(slot_readable(MAPS(SLOT_B_OFFSET), FLASH), SLOT_SIZE);
    CHECK_EQ(slot_readable(0x01000010, 16 * MB), 1 * MB);   // a smaller slot
    CHECK_EQ(slot_readable(0x04000010, 4 * MB), 4 * MB - 0x10000);    // never past flash
    CHECK_EQ(slot_readable(0x04000410, 4 * MB), 0);
}

// The slots are where the layout says: apart, aligned, below what follows them.
TEST(layout) {
    CHECK_EQ(SLOT_A_OFFSET + SLOT_SIZE, SLOT_B_OFFSET);
    CHECK_EQ(SLOT_B_OFFSET + SLOT_SIZE, UPDRUN_FIRST_OFFSET);
    CHECK_EQ(UPDRUN_FIRST_OFFSET + 4096, UPDRUN_FLAG_OFFSET);
    CHECK_EQ(UPDRUN_FLAG_OFFSET + 4096, UPDRUN_RECORD_OFFSET);
    CHECK(UPDRUN_RECORD_OFFSET + 4096 <= FLASH - 10 * 4096);        // the stores, core/flashlayout.h
    CHECK(SLOT_A_OFFSET >= 2 * 4096 && SLOT_A_OFFSET % 4096 == 0 && SLOT_SIZE % 4096 == 0);
}

TEST(records) {
    static uint8_t img[2000];
    char v[16];
#define PUT(at, s) memcpy(img + (at), s, sizeof(s))
#define FIND(len) slot_find_record(img, len, "SOS-VERSION=", v, sizeof(v))
    memset(img, 0xff, sizeof(img));
    CHECK(!FIND(sizeof(img)));
    // Wherever it is: over the seams of the pieces it is read in, and at the end.
    for (size_t at = 0; at + sizeof("SOS-VERSION=v0.2.0-5") <= sizeof(img); at++) {
        memset(img, 0xff, sizeof(img));
        PUT(at, "SOS-VERSION=v0.2.0-5");
        CHECK(FIND(sizeof(img)) && !strcmp(v, "v0.2.0-5"));
    }
    // The mark alone, then the record.
    memset(img, 0xff, sizeof(img));
    PUT(100, "SOS-VERSION=");
    CHECK(!FIND(sizeof(img)));
    PUT(700, "SOS-VERSION=x");
    CHECK(FIND(sizeof(img)) && !strcmp(v, "x"));
    // What doesn't fit, or doesn't end, or ends otherwise, is not one.
    memset(img, 0xff, sizeof(img));
    PUT(10, "SOS-VERSION=0123456789abcde");
    CHECK(FIND(sizeof(img)) && !strcmp(v, "0123456789abcde"));
    PUT(10, "SOS-VERSION=0123456789abcdef");
    CHECK(!FIND(sizeof(img)));
    PUT(10, "SOS-VERSION=v1\n");
    CHECK(!FIND(sizeof(img)));
    memset(img, 'x', sizeof(img));
    PUT(10, "SOS-VERSION=v1");
    CHECK(!FIND(24));                                   // cut before the NUL
    CHECK(!FIND(22));
    CHECK(!FIND(0));
    CHECK(FIND(25) && !strcmp(v, "v1"));
}

TEST_MAIN(RUN(which_slot); RUN(how_far); RUN(layout); RUN(records);)
