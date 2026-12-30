// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/memlimit.c: a test build's tunable memory limits (`mem limit`,
// docs/design/psram.md §7, #1111 phase 1c): the defaults, the ranges and steps, what counts as
// changed, and the reset.

#include "core/memlimit.h"

#include "test.h"

TEST(defaults_until_set) {
    memlimit_reset();
    for (unsigned i = 0; i < MEMLIMIT_COUNT; i++) {
        CHECK_EQ(memlimit_get((memlimit_t)i), memlimit_default((memlimit_t)i));
        CHECK_EQ(memlimit_get((memlimit_t)i), memlimit_info((memlimit_t)i)->def);
        CHECK(!memlimit_changed((memlimit_t)i));
    }
#if SOS_BOARD_PLUS2
    CHECK_EQ(memlimit_get(MEMLIMIT_LUA), 64 * 1024);
    CHECK_EQ(memlimit_get(MEMLIMIT_TAR_PATHS), 16384);
#else
    CHECK_EQ(memlimit_get(MEMLIMIT_LUA), 128 * 1024);
    CHECK_EQ(memlimit_get(MEMLIMIT_TAR_PATHS), 4096);
#endif
    CHECK_EQ(memlimit_get(MEMLIMIT_EDIT_TEXT), 128 * 1024);         // the editor's, as before
    CHECK(memlimit_info(MEMLIMIT_COUNT) == NULL);
    CHECK_EQ(memlimit_get(MEMLIMIT_COUNT), 0);
}

TEST(set_by_name_within_range) {
    memlimit_reset();
    memlimit_t id = MEMLIMIT_COUNT;
    const char *why = NULL;
    CHECK(memlimit_set("lua", 512 * 1024, &id, &why));
    CHECK_EQ(id, MEMLIMIT_LUA);
    CHECK_EQ(memlimit_get(MEMLIMIT_LUA), 512 * 1024);
    CHECK(memlimit_changed(MEMLIMIT_LUA));
    CHECK(!memlimit_changed(MEMLIMIT_TAR_PATHS));
    CHECK(memlimit_set("lua", MEMLIMIT_LUA_MAX, NULL, &why));      // the ends are in
    CHECK(memlimit_set("lua", MEMLIMIT_LUA_MIN, NULL, &why));
    CHECK(!memlimit_set("lua", MEMLIMIT_LUA_MAX + 1, NULL, &why));
    CHECK(!strcmp(why, "out of range"));
    CHECK(!memlimit_set("lua", MEMLIMIT_LUA_MIN - 1, NULL, &why));
    CHECK_EQ(memlimit_get(MEMLIMIT_LUA_PSRAM), 2u * 1024 * 1024);  // the default (#1169)
    CHECK(memlimit_set("lua-psram", 4 * 1024 * 1024, &id, &why));  // its own, apart from lua's
    CHECK_EQ(id, MEMLIMIT_LUA_PSRAM);
    CHECK_EQ(memlimit_get(MEMLIMIT_LUA_PSRAM), 4u * 1024 * 1024);
    CHECK(memlimit_changed(MEMLIMIT_LUA_PSRAM));
    CHECK(memlimit_get(MEMLIMIT_LUA) != 4u * 1024 * 1024);
    CHECK_EQ(memlimit_get(MEMLIMIT_LUA), MEMLIMIT_LUA_MIN);         // a refusal changes nothing
    CHECK(!memlimit_set("nope", 1, NULL, &why));
    CHECK(!strcmp(why, "no such limit"));
}

// The editor's text (phase 5): its own name, its range, back to the default.
TEST(the_editors_limit) {
    memlimit_reset();
    memlimit_t id = MEMLIMIT_COUNT;
    const char *why = NULL;
    CHECK(memlimit_set("edit", 1024 * 1024, &id, &why));
    CHECK_EQ(id, MEMLIMIT_EDIT_TEXT);
    CHECK_EQ(memlimit_get(MEMLIMIT_EDIT_TEXT), 1024u * 1024);
    CHECK(memlimit_changed(MEMLIMIT_EDIT_TEXT));
    CHECK(memlimit_set("edit", MEMLIMIT_EDIT_TEXT_MAX, NULL, &why));
    CHECK(!memlimit_set("edit", MEMLIMIT_EDIT_TEXT_MAX + 1, NULL, &why));
    CHECK(!strcmp(why, "out of range"));
    CHECK(!memlimit_set("edit", MEMLIMIT_EDIT_TEXT_MIN - 1, NULL, &why));
    CHECK(!strcmp(memlimit_info(MEMLIMIT_EDIT_TEXT)->name, "edit"));
    CHECK(memlimit_set("edit", MEMLIMIT_EDIT_TEXT_DEFAULT, NULL, &why));
    CHECK(!memlimit_changed(MEMLIMIT_EDIT_TEXT));
}

TEST(steps) {
    memlimit_reset();
    const char *why;
    CHECK(memlimit_set("tar", 65536, NULL, &why));
    CHECK(!memlimit_set("tar", 5000, NULL, &why));
    CHECK(!strcmp(why, "not a multiple of 512"));
    CHECK_EQ(memlimit_get(MEMLIMIT_TAR_PATHS), 65536);
    CHECK(memlimit_set("gzip-window", 32768, NULL, &why));
    CHECK(!memlimit_set("gzip-window", 3000, NULL, &why));
    CHECK(!strcmp(why, "not a power of two"));
    CHECK(!memlimit_set("gzip-window", 256, NULL, &why));          // below zlib's gzip least
    CHECK(memlimit_set("gzip-mem", 9, NULL, &why));
    CHECK(!memlimit_set("gzip-mem", 10, NULL, &why));
    CHECK(!memlimit_set("gzip-mem", 0, NULL, &why));
}

TEST(back_to_the_default_is_unchanged) {
    memlimit_reset();
    const char *why;
    CHECK(memlimit_set("tar", 8192, NULL, &why));
    CHECK(memlimit_changed(MEMLIMIT_TAR_PATHS));
    CHECK(memlimit_set("tar", MEMLIMIT_TAR_PATHS_DEFAULT, NULL, &why));
    CHECK(!memlimit_changed(MEMLIMIT_TAR_PATHS));
    CHECK(memlimit_set("gzip-mem", 3, NULL, &why));
    memlimit_reset();
    CHECK(!memlimit_changed(MEMLIMIT_GZIP_MEM));
    CHECK_EQ(memlimit_get(MEMLIMIT_GZIP_MEM), 6);
}

TEST(defaults_are_in_range_and_on_steps) {
    for (unsigned i = 0; i < MEMLIMIT_COUNT; i++) {
        const memlimit_info_t *in = memlimit_info((memlimit_t)i);
        CHECK(in->min <= in->def && in->def <= in->max);
        const char *why;
        CHECK(memlimit_set(in->name, in->def, NULL, &why));
        CHECK(memlimit_set(in->name, in->max, NULL, &why));
        CHECK(memlimit_set(in->name, in->min, NULL, &why));
    }
    memlimit_reset();
}

TEST(values_as_typed) {
    uint32_t v = 0;
    CHECK_EQ(memlimit_parse("131072", &v), MEMLIMIT_PARSED);
    CHECK_EQ(v, 131072);
    CHECK_EQ(memlimit_parse("512K", &v), MEMLIMIT_PARSED);
    CHECK_EQ(v, 512 * 1024);
    CHECK_EQ(memlimit_parse("512k", &v), MEMLIMIT_PARSED);
    CHECK_EQ(memlimit_parse("8M", &v), MEMLIMIT_PARSED);
    CHECK_EQ(v, 8 * 1024 * 1024);
    CHECK_EQ(memlimit_parse("8388608", &v), MEMLIMIT_PARSED);   // the largest range's end
    CHECK_EQ(memlimit_parse("0009", &v), MEMLIMIT_PARSED);      // leading zeros: not "too large"
    CHECK_EQ(v, 9);
    CHECK_EQ(memlimit_parse("00000000009", &v), MEMLIMIT_PARSED);
    // Too large: past every range, whatever the digits; no wrap.
    CHECK_EQ(memlimit_parse("8388609", &v), MEMLIMIT_TOO_LARGE);
    CHECK_EQ(memlimit_parse("9M", &v), MEMLIMIT_TOO_LARGE);
    CHECK_EQ(memlimit_parse("8193K", &v), MEMLIMIT_TOO_LARGE);
    CHECK_EQ(memlimit_parse("12345678", &v), MEMLIMIT_TOO_LARGE);
    CHECK_EQ(memlimit_parse("99999999999999999999", &v), MEMLIMIT_TOO_LARGE);
    CHECK_EQ(memlimit_parse("4294967296", &v), MEMLIMIT_TOO_LARGE);
    CHECK_EQ(memlimit_parse("4096M", &v), MEMLIMIT_TOO_LARGE);   // 2^32: would wrap to 0
    // Not numbers.
    v = 77;
    CHECK_EQ(memlimit_parse(NULL, &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("K", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("12KB", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("-1", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("1.5M", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("12 ", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(memlimit_parse("default", &v), MEMLIMIT_NOT_A_NUMBER);
    CHECK_EQ(v, 77);                                            // untouched on a refusal
}

// A Plus 2 W whose PSRAM isn't found has the Pico 2 W's memory, and its limits.
TEST(without_psram) {
    static const struct { memlimit_t id; const char *name; uint32_t small, plus; } t[] = {
        {MEMLIMIT_EXT4_CACHE, "ext4-cache", 8, 64},
        {MEMLIMIT_EXT4_BUDGET, "ext4-budget", 64 * 1024, 512 * 1024},
    };
    memlimit_reset();
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        const char *why;
        CHECK_EQ(memlimit_for(t[i].id, false), t[i].small);
        CHECK_EQ(memlimit_for(t[i].id, true), SOS_BOARD_PLUS2 ? t[i].plus : t[i].small);
        CHECK(memlimit_set(t[i].name, t[i].small * 2, NULL, &why));     // by hand: that, on both
        CHECK_EQ(memlimit_for(t[i].id, false), t[i].small * 2);
        CHECK_EQ(memlimit_for(t[i].id, true), t[i].small * 2);
        CHECK_EQ(memlimit_default_for(t[i].id, false), t[i].small);     // what `mem limit` shows beside it
        CHECK_EQ(memlimit_default_for(t[i].id, true), memlimit_default(t[i].id));
    }
    memlimit_reset();
    for (unsigned i = 0; i < MEMLIMIT_COUNT; i++)
        CHECK_EQ(memlimit_for((memlimit_t)i, true), memlimit_default((memlimit_t)i));
    CHECK_EQ(memlimit_for(MEMLIMIT_EDIT_TEXT, false), memlimit_get(MEMLIMIT_EDIT_TEXT));
}

TEST_MAIN(
    RUN(without_psram);
    RUN(defaults_until_set);
    RUN(set_by_name_within_range);
    RUN(the_editors_limit);
    RUN(steps);
    RUN(back_to_the_default_is_unchanged);
    RUN(defaults_are_in_range_and_on_steps);
    RUN(values_as_typed);
)
