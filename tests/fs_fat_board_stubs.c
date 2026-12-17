// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the FatFs backend needs from the board, for host tests that link it without the card
// (src/fs/fat/freecount.c, src/fs/fs_fat_vol.c):
//
// - src/files/sdcard.c's sdcard_long_call(): no watchdog to feed (tests/test_freecount.c has its
//   own, which does), and sdcard_count_mount(): the tests give their own card ids.
// - src/fs/fat/dirtable_board.c's card events: the board's directory tables aren't built here
//   (tests/test_dirtable*.c drive the tables themselves).
// - lib/sdcard's FRESULT_str(), weak: several tests word FRESULTs their own way. A test that
//   wants FatFs's real words links lib/sdcard/src/f_util.c as a source, not from an archive (an
//   archive's copy isn't pulled in once this one answers the reference).

#include "f_util.h"
#include "files/sdcard.h"
#if SOS_HAVE_DIRTABLE
#include "fs/fat/dirtable_board.h"
#endif

bool sdcard_long_call(bool on) {
    (void)on;
    return false;
}

void sdcard_count_mount(void) {
}

#if SOS_HAVE_DIRTABLE
void dirtable_board_init(void) {
}

void dirtable_board_poll(void) {
}

void dirtable_board_card_off(void) {
}
#endif

__attribute__((weak)) const char *FRESULT_str(FRESULT fr) {
    (void)fr;
    return "FatFs error";
}
