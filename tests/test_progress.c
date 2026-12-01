// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/progress.h: the progress floor HTTP bodies and IMAP answers use (#532).

#include "net/progress.h"
#include "test.h"

TEST(a_drip_fails_at_the_end_of_its_window) {
    progress_t p;
    progress_restart(&p, 1000);
    uint32_t t = 1000;
    for (int i = 0; i < 59; i++) {              // a byte a second for 59 s: still in the window
        t += 1000;
        progress_add(&p, 1);
        CHECK(progress_ok(&p, t, 60000, 4096));
    }
    t += 1000;
    progress_add(&p, 1);
    CHECK(!progress_ok(&p, t, 60000, 4096));    // 60 bytes in 60 s: under the floor
}

TEST(enough_bytes_start_a_new_window) {
    progress_t p;
    progress_restart(&p, 0);
    progress_add(&p, 5000);
    CHECK(progress_ok(&p, 60000, 60000, 4096)); // the window ends with enough: a new one
    CHECK_EQ(p.window_ms, 60000);
    CHECK_EQ(p.bytes, 0);
    progress_add(&p, 100);
    CHECK(progress_ok(&p, 119999, 60000, 4096));
    CHECK(!progress_ok(&p, 120000, 60000, 4096));
}

TEST(restart_forgives_our_pauses_and_the_clock_wraps) {
    progress_t p;
    progress_restart(&p, UINT32_MAX - 1000);    // the 32-bit ms clock wraps after 49 days
    CHECK(progress_ok(&p, 50000, 120000, 1024));
    progress_restart(&p, 50000);
    CHECK(progress_ok(&p, 169999, 120000, 1024));
    CHECK(!progress_ok(&p, 170000, 120000, 1024));
    progress_add(&p, UINT32_MAX);               // saturates rather than wrapping
    progress_add(&p, 10);
    CHECK_EQ(p.bytes, UINT32_MAX);
}

TEST_MAIN(
    RUN(a_drip_fails_at_the_end_of_its_window);
    RUN(enough_bytes_start_a_new_window);
    RUN(restart_forgives_our_pauses_and_the_clock_wraps);
)
