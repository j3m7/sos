// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/slot.c: the slot an image runs from, out of the QMI's ATRANS0. The values are those
// read on dev-3 (docs/design/ota.md §10).

#include "test.h"

#include "core/slot.h"

#define MB (1024u * 1024u)

TEST(which_slot) {
    CHECK_EQ(slot_of(0x04000000), SLOT_NONE);           // no partition table
    CHECK_EQ(slot_of(0x04000010), SLOT_A);
    CHECK_EQ(slot_of(0x04000410), SLOT_B);
    CHECK_EQ(slot_of(0x04000400), SLOT_OTHER);
    CHECK_EQ(slot_of(0x04000001), SLOT_OTHER);
    CHECK_EQ(slot_of(0x0000f010), SLOT_A);              // bits 12 to 15 aren't the offset's
}

TEST(how_far) {
    CHECK_EQ(slot_readable(0x04000000, 4 * MB), 4 * MB);
    CHECK_EQ(slot_readable(0x04000000, 16 * MB), 16 * MB);  // the other registers map the rest
    CHECK_EQ(slot_readable(0x04000010, 16 * MB), SLOT_SIZE);
    CHECK_EQ(slot_readable(0x04000410, 16 * MB), SLOT_SIZE);
    CHECK_EQ(slot_readable(0x01000010, 16 * MB), 1 * MB);   // a smaller slot
    CHECK_EQ(slot_readable(0x04000010, 4 * MB), 4 * MB - SLOT_A_OFFSET);    // never past flash
    CHECK_EQ(slot_readable(0x04000410, 4 * MB), 0);
}

// The slots are where the layout says: apart, aligned, below what follows them.
TEST(layout) {
    CHECK_EQ(SLOT_A_OFFSET + SLOT_SIZE, SLOT_B_OFFSET);
    CHECK_EQ(SLOT_B_OFFSET + SLOT_SIZE, 0x810000);
}

TEST_MAIN(RUN(which_slot); RUN(how_far); RUN(layout);)
