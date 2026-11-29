// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/bigjob.c: one archive job at a time across all shells.

#include "files/bigjob.h"
#include "test.h"

static int shell_a, shell_b;                 // two owners (shells)

TEST(one_at_a_time) {
    CHECK(bigjob_running() == NULL);
    CHECK(bigjob_try_begin("fetch", &shell_a) == NULL);
    CHECK(!strcmp(bigjob_running(), "fetch"));
    const char *other = bigjob_try_begin("gunzip", &shell_b);
    CHECK(other && !strcmp(other, "fetch"));        // refused, naming the one running
    CHECK(!strcmp(bigjob_running(), "fetch"));      // still the first
    bigjob_end(&shell_b);                           // not the holder: nothing changes
    CHECK(!strcmp(bigjob_running(), "fetch"));
    bigjob_end(&shell_a);
    CHECK(bigjob_running() == NULL);
    CHECK(bigjob_try_begin("gunzip", &shell_b) == NULL);    // free again
    bigjob_end(&shell_b);
    bigjob_end(&shell_b);                           // harmless with none running
    CHECK(bigjob_running() == NULL);
}

// The commands of one line (`fetch <url> - | gunzip | tar x`) share the slot, and it is freed
// only when the last of them ends, in whatever order they end.
TEST(one_line_shares_the_slot) {
    CHECK(bigjob_try_begin("fetch", &shell_a) == NULL);
    CHECK(bigjob_try_begin("gunzip", &shell_a) == NULL);
    CHECK(bigjob_try_begin("tar", &shell_a) == NULL);
    CHECK(!strcmp(bigjob_running(), "fetch"));      // the first name given
    bigjob_end(&shell_a);                           // fetch ends first
    CHECK(!strcmp(bigjob_try_begin("fetch", &shell_b), "fetch"));  // still held
    bigjob_end(&shell_a);
    CHECK(bigjob_running() != NULL);
    bigjob_end(&shell_a);
    CHECK(bigjob_running() == NULL);
    CHECK(bigjob_try_begin("fetch", &shell_b) == NULL);
    bigjob_end(&shell_b);
}

TEST(busy_message) {
    char msg[80];
    snprintf(msg, sizeof(msg), BIGJOB_BUSY_FMT, "tar");
    CHECK(!strcmp(msg, "busy: tar is running in another shell\n"));
}

TEST_MAIN(
    RUN(one_at_a_time);
    RUN(one_line_shares_the_slot);
    RUN(busy_message);
)
