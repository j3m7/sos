// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/poweroff.c: when it is safe to cut the power, and what is said if not.
#include "core/poweroff.h"
#include "core/wdog.h"

#include <string.h>

#include "core/clocks.h"
#include "core/core1.h"
#include "core/logfile.h"
#include "core/updrun.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "test.h"

// The board, as the stubs below show it; `did` records the calls that change something.
static struct {
    bool mounted, ro, core1, unmount_fails, damaged;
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
void wdog_feed(void) {}
bool updrun_damaged(void) { return b.damaged; }
void clocks_reboot(void) { did("R"); }

static char text[POWEROFF_TEXT_MAX];
static unsigned id;

static void board(void) {
    poweroff_cancel(id);
    memset(&b, 0, sizeof(b));
    b.mounted = true;
    strcpy(text, "?");
}

#define HAS(s) CHECK(strstr(text, s) != NULL)

TEST(idle_it_writes_unmounts_and_is_ready) {
    board();
    CHECK((id = poweroff_begin(true, 1000)) != 0);
    CHECK_EQ(b.did[0], '\0');                   // the caller logs who asked, then it is written
    CHECK_EQ(poweroff_step(id, 1000, text, sizeof(text)), POWEROFF_READY);
    CHECK(!strcmp(b.did, "FCFCUR"));
    CHECK_EQ(text[0], '\0');
}

TEST(open_files_get_ten_seconds) {
    board();
    b.holders = 2;
    CHECK((id = poweroff_begin(false, 1000)) != 0);
    CHECK(poweroff_waits_for(text, sizeof(text)));
    HAS("2 holders of open files");
    CHECK_EQ(poweroff_step(id, 1000 + POWEROFF_WAIT_US - 1, text, sizeof(text)), POWEROFF_WAITING);
    CHECK_EQ(text[0], '\0');
    CHECK(!strcmp(b.did, "FC"));                // written before the wait, once
    CHECK_EQ(poweroff_step(id, 1000 + POWEROFF_WAIT_US - 1, text, sizeof(text)), POWEROFF_WAITING);
    CHECK(!strcmp(b.did, "FC"));
    b.holders = 1;
    CHECK_EQ(poweroff_step(id, 1000 + POWEROFF_WAIT_US, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("refused: 1 holder of open files");
    HAS("What was written is on the card, and the card is still mounted");
    CHECK(!strchr(b.did, 'U') && b.mounted);
    b.holders = 0;                              // it ended: the next one goes through
    CHECK((id = poweroff_begin(false, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_READY);
}

TEST(files_that_close_in_time_let_it_go_on) {
    board();
    b.holders = 1;
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 5000000, text, sizeof(text)), POWEROFF_WAITING);
    b.holders = 0;
    CHECK_EQ(poweroff_step(id, 5100000, text, sizeof(text)), POWEROFF_READY);
}

TEST(only_a_halt_waits_for_core_1) {
    board();
    b.core1 = true;
    CHECK((id = poweroff_begin(false, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_READY);
    board();
    b.core1 = true;
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_WAITING);
    CHECK_EQ(poweroff_step(id, POWEROFF_WAIT_US, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("a task running on core 1");
    b.task = "lua";
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK(poweroff_waits_for(text, sizeof(text)));
    HAS("lua running on core 1");
}

TEST(a_card_job_is_refused_at_once) {
    board();
    b.busy = "sd format running";
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("refused: sd format running. Nothing was unmounted");
    CHECK(!strchr(b.did, 'U'));
}

TEST(a_failed_commit_is_not_safe) {
    board();
    b.commit_err = "write error";
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("(write error); not safe to cut power yet");
    CHECK(!strchr(b.did, 'U'));
}

TEST(a_read_only_card_is_unmounted_and_the_loss_said) {
    board();
    b.commit_err = "read-only";
    b.ro = true;
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_READY_LOST);
    HAS("read-only after an error");
    CHECK(!b.mounted);
    board();
    b.unmount_fails = true;
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_READY_LOST);
    HAS("failed its last writes");
}

TEST(without_a_card_it_still_keeps_it_unmounted) {
    board();
    b.mounted = false;
    b.holders = 1;                              // holds count only on a mounted card
    CHECK((id = poweroff_begin(true, 0)) != 0);
    CHECK_EQ(poweroff_step(id, 0, text, sizeof(text)), POWEROFF_READY);
    CHECK(strchr(b.did, 'U') != NULL);
}

TEST(one_at_a_time_until_it_ends_or_is_cancelled) {
    board();
    b.holders = 1;
    CHECK((id = poweroff_begin(false, 0)) != 0);
    CHECK(!poweroff_begin(true, 0));
    poweroff_cancel(id);
    CHECK(!strchr(b.did, 'U'));
    CHECK((id = poweroff_begin(true, 0)) != 0);
}

// A `poweroff` stopped with Ctrl-Z is never stepped: it must not keep the button out for good.
TEST(a_stopped_one_is_taken_over_and_then_ends) {
    board();
    b.holders = 1;
    unsigned old = poweroff_begin(false, 0);
    CHECK(old != 0);
    CHECK_EQ(poweroff_begin(true, POWEROFF_WAIT_US + POWEROFF_STALE_US - 1), 0);
    CHECK((id = poweroff_begin(true, POWEROFF_WAIT_US + POWEROFF_STALE_US)) != 0);
    CHECK(id != old);
    CHECK_EQ(poweroff_step(old, 20000000, text, sizeof(text)), POWEROFF_REFUSED);
    HAS("another one took over");
    poweroff_cancel(old);                       // nor does its end end the new one
    CHECK_EQ(poweroff_step(id, 20000000, text, sizeof(text)), POWEROFF_WAITING);
    CHECK_EQ(poweroff_step(0, 20000000, text, sizeof(text)), POWEROFF_REFUSED);
}

// With damaged firmware in flash it warns, and does all it does otherwise.
TEST(damaged_firmware_is_warned_of_and_never_refused) {
    for (int halt = 0; halt < 2; halt++) {
        board();
        CHECK(!poweroff_warning());
        b.damaged = true;
        const char *w = poweroff_warning();
        CHECK(w && strstr(w, "damaged") && strstr(w, "over USB before you cut the power"));
        CHECK((id = poweroff_begin(halt, 1000)) != 0);
        CHECK_EQ(poweroff_step(id, 1000, text, sizeof(text)), POWEROFF_READY);
        CHECK(!b.mounted);
        CHECK_EQ(text[0], '\0');
    }
}

TEST_MAIN(
    RUN(damaged_firmware_is_warned_of_and_never_refused);
    RUN(a_stopped_one_is_taken_over_and_then_ends);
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
