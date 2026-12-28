// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/poweroff.c: when it is safe to cut the power, and what is said if not.
#include "core/poweroff.h"

#include <string.h>

#include "core/clocks.h"
#include "core/core1.h"
#include "core/logfile.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "test.h"

// The board, as the stubs below show it; `did` records the calls that change something.
static struct {
    bool mounted, ro, core1, unmount_fails;
    int holders;
    const char *busy, *commit_err, *task;
    char did[64];
} b;

static void did(const char *what) { strcat(b.did, what); }

bool sdcard_mounted(void) { return b.mounted; }
bool sdcard_read_only(void) { return b.ro; }
const char *sdcard_busy(void) { return b.busy; }
const char *sdcard_commit(void) { did("C"); return b.commit_err; }
bool sdcard_unmount_by_hand(const char *cause) {
    CHECK(!strcmp(cause, "poweroff"));
    did("U");
    b.mounted = false;
    return !b.unmount_fails;
}
bool files_busy(void) { return b.holders > 0; }
int files_holders(void) { return b.holders; }
bool core1_running(void) { return b.core1; }
const char *core1_task_name(void) { return b.task; }
void logfile_flush(void) { did("F"); }
void clocks_reboot(void) { did("R"); }

static char text[POWEROFF_TEXT_MAX];

static void board(void) {
    poweroff_cancel();
    memset(&b, 0, sizeof(b));
    b.mounted = true;
    strcpy(text, "?");
}

#define HAS(s) CHECK(strstr(text, s) != NULL)

TEST(idle_it_writes_unmounts_and_is_ready) {
    board();
    CHECK(poweroff_begin(true, 1000));
    CHECK(!strcmp(b.did, "FC"));                // before any wait
    CHECK_EQ(poweroff_step(1000, text, sizeof(text)), POWEROFF_READY);
    CHECK(!strcmp(b.did, "FCFCUR"));
    CHECK_EQ(text[0], '\0');
}

TEST(open_files_get_ten_seconds) {
    board();
    b.holders = 2;
    CHECK(poweroff_begin(false, 1000));
    CHECK(poweroff_waits_for(text, sizeof(text)));
    HAS("2 holders of open files");
    CHECK_EQ(poweroff_step(1000 + POWEROFF_WAIT_US - 1, text, sizeof(text)), POWEROFF_WAITING);
    CHECK_EQ(text[0], '\0');
    b.holders = 1;
    CHECK_EQ(poweroff_step(1000 + POWEROFF_WAIT_US, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("refused: 1 holder of open files");
    HAS("What was written is on the card, and the card is still mounted");
    CHECK(!strchr(b.did, 'U') && b.mounted);
    b.holders = 0;                              // it ended: the next one goes through
    CHECK(poweroff_begin(false, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_READY);
}

TEST(files_that_close_in_time_let_it_go_on) {
    board();
    b.holders = 1;
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(5000000, text, sizeof(text)), POWEROFF_WAITING);
    b.holders = 0;
    CHECK_EQ(poweroff_step(5100000, text, sizeof(text)), POWEROFF_READY);
}

TEST(only_a_halt_waits_for_core_1) {
    board();
    b.core1 = true;
    CHECK(poweroff_begin(false, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_READY);
    board();
    b.core1 = true;
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_WAITING);
    CHECK_EQ(poweroff_step(POWEROFF_WAIT_US, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("a task running on core 1");
    b.task = "lua";
    CHECK(poweroff_begin(true, 0));
    CHECK(poweroff_waits_for(text, sizeof(text)));
    HAS("lua running on core 1");
}

TEST(a_card_job_is_refused_at_once) {
    board();
    b.busy = "sd format running";
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("refused: sd format running. Nothing was unmounted");
    CHECK(!strchr(b.did, 'U'));
}

TEST(a_failed_commit_is_not_safe) {
    board();
    b.commit_err = "write error";
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("(write error); not safe to cut power yet");
    CHECK(!strchr(b.did, 'U'));
}

TEST(a_read_only_card_is_unmounted_and_the_loss_said) {
    board();
    b.commit_err = "read-only";
    b.ro = true;
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_READY_LOST);
    HAS("read-only after an error");
    CHECK(!b.mounted);
    board();
    b.unmount_fails = true;
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_READY_LOST);
    HAS("failed its last writes");
}

TEST(without_a_card_it_still_keeps_it_unmounted) {
    board();
    b.mounted = false;
    b.holders = 1;                              // holds count only on a mounted card
    CHECK(poweroff_begin(true, 0));
    CHECK_EQ(poweroff_step(0, text, sizeof(text)), POWEROFF_READY);
    CHECK(strchr(b.did, 'U') != NULL);
}

TEST(one_at_a_time_until_it_ends_or_is_cancelled) {
    board();
    b.holders = 1;
    CHECK(poweroff_begin(false, 0));
    CHECK(!poweroff_begin(true, 0));
    poweroff_cancel();
    CHECK(!strchr(b.did, 'U'));
    CHECK(poweroff_begin(true, 0));
}

TEST_MAIN(
    RUN(idle_it_writes_unmounts_and_is_ready);
    RUN(open_files_get_ten_seconds);
    RUN(files_that_close_in_time_let_it_go_on);
    RUN(only_a_halt_waits_for_core_1);
    RUN(a_card_job_is_refused_at_once);
    RUN(a_failed_commit_is_not_safe);
    RUN(a_read_only_card_is_unmounted_and_the_loss_said);
    RUN(without_a_card_it_still_keeps_it_unmounted);
    RUN(one_at_a_time_until_it_ends_or_is_cancelled);
)
