// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/codeuse.c: how often programs were started since the boot, and when each was last used.

#include "core/codeuse.h"

#include <stdio.h>
#include <string.h>

#include "test.h"

static codeuse_t u;
static const uint8_t *key(unsigned i) {
    static uint8_t k[32];
    memset(k, 7, sizeof k);
    memcpy(k, &i, sizeof i);
    return k;
}
static void start(unsigned i, bool flash, uint32_t s) { codeuse_start(&u, key(i), "/var/bin/x", 4096, flash, s); }

TEST(starts_and_ends) {
    memset(&u, 0, sizeof u);
    CHECK(!codeuse_find(&u, key(0)) && !codeuse_find(&u, key(1)));
    codeuse_end(&u, key(1), 5);                     // never started
    CHECK(!codeuse_find(&u, key(1)));
    start(1, false, 10);
    start(1, true, 20);
    const codeuse_line_t *l = codeuse_find(&u, key(1));
    CHECK(l && l->starts == 2 && l->flash == 1 && l->running == 2 && l->last_s == 20 && l->bytes == 4096 && !strcmp(l->name, "x"));
    codeuse_end(&u, key(1), 30);
    CHECK(l->running == 1 && l->last_s == 30);
    codeuse_end(&u, key(1), 40);
    codeuse_end(&u, key(1), 50);                    // once too often
    CHECK(l->running == 0 && l->last_s == 40 && l->starts == 2 && !u.lost);
}

TEST(the_order) {
    uint8_t order[CODEUSE_LINES];
    memset(&u, 0, sizeof u);
    CHECK_EQ(codeuse_order(&u, order), 0);
    for (unsigned i = 1; i <= 4; i++)
        start(i, false, 10);                        // all within a second: still one after the other
    codeuse_end(&u, key(3), 10);
    codeuse_end(&u, key(1), 10);
    CHECK_EQ(codeuse_order(&u, order), 4);
    static const unsigned want[] = {4, 2, 1, 3};    // these two run; the first ended last
    for (unsigned i = 0; i < 4; i++)
        CHECK(!memcmp(u.line[order[i]].key, key(want[i]), CODEUSE_KEY));
}

// Full: the one used longest ago goes, never one that runs. If all run, the new one isn't counted.
TEST(no_more_lines) {
    uint8_t order[CODEUSE_LINES];
    memset(&u, 0, sizeof u);
    for (unsigned i = 0; i < CODEUSE_LINES; i++)
        start(i, false, i);
    CHECK(!u.lost && codeuse_order(&u, order) == CODEUSE_LINES);
    start(1000, false, 100);
    CHECK(u.lost && !codeuse_find(&u, key(1000)));
    codeuse_end(&u, key(1000), 101);
    codeuse_end(&u, key(9), 102);
    codeuse_end(&u, key(5), 103);
    start(1001, true, 104);
    CHECK(codeuse_find(&u, key(1001)) && !codeuse_find(&u, key(9)) && codeuse_find(&u, key(5)) && codeuse_find(&u, key(0)));
    CHECK_EQ(codeuse_find(&u, key(1001))->starts, 1);
    CHECK_EQ(codeuse_order(&u, order), CODEUSE_LINES);
}

TEST(names) {
    static const struct { const char *path, *name; } of[] = {
        {"/var/bin/mail", "mail"}, {"mail", "mail"}, {"/", ""},
        {"/b/123456789012345678901234567890", "12345678901234567890123456789"},
        {"/b/1234567890123456789012345678\xc3\xa9", "1234567890123456789012345678"},        // no half character
    };
    for (unsigned i = 0; i < sizeof of / sizeof *of; i++) {
        memset(&u, 0, sizeof u);
        codeuse_start(&u, key(i), of[i].path, 1, false, 1);
        CHECK(!strcmp(codeuse_find(&u, key(i))->name, of[i].name));
    }
}

TEST_MAIN(RUN(starts_and_ends); RUN(the_order); RUN(no_more_lines); RUN(names);)
