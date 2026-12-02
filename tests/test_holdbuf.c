// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/holdbuf.c: output held for a terminal that isn't there now (#701).

#include <stdio.h>
#include <string.h>

#include "shell/holdbuf.h"
#include "test.h"

#define CHECK_STR(actual, expected) do {                                                    \
        if (strcmp((actual), (expected)) != 0)                                              \
            fprintf(stderr, "    got %s\n    want %s\n", (actual), (expected));               \
        CHECK(strcmp((actual), (expected)) == 0);                                           \
    } while (0)

static char out[4096];
static size_t out_len;

static void w(void *ctx, const char *s, int n) {
    (void)ctx;
    CHECK(out_len + (size_t)n < sizeof(out));
    memcpy(out + out_len, s, (size_t)n);
    out_len += (size_t)n;
    out[out_len] = '\0';
}

static char mem[16];
static holdbuf_t h;

static void start(void) {
    holdbuf_init(&h, mem, sizeof(mem));
    out_len = 0;
    out[0] = '\0';
}

static void put(const char *s) {
    holdbuf_put(&h, s, strlen(s));
}

static void replay(void) {
    holdbuf_replay(&h, w, NULL, "\n");
}

// What fits is replayed as it was, with no note, and leaves it empty.
TEST(what_fits_comes_back_whole) {
    start();
    put("ab\n");
    put("cd");
    CHECK_EQ(holdbuf_room(&h), 11u);
    replay();
    CHECK_STR(out, "ab\ncd");
    CHECK_EQ(holdbuf_room(&h), 16u);
    out_len = 0;
    out[0] = '\0';
    replay();                                   // nothing left
    CHECK_STR(out, "");
}

// Past the room the oldest go; the replay starts at the first whole line and says how much.
TEST(overflow_keeps_the_newest_from_a_whole_line) {
    start();
    put("line one\n");                          // 9
    put("line two\n");                          // 18: "line o" (... 2 bytes) gone
    CHECK_EQ(holdbuf_room(&h), 0u);
    replay();
    CHECK_STR(out, "[... 9 bytes not shown ...]\nline two\n");
}

// Cut exactly at a line's end: nothing more is skipped.
TEST(overflow_cut_at_a_line_end) {
    start();
    put("abc\n");
    put("0123456789ab");                        // 16: full
    put("XYZW");                                // "abc\n" goes, whole
    replay();
    CHECK_STR(out, "[... 4 bytes not shown ...]\n0123456789abXYZW");
}

// Wrapping round the end of the buffer, more than once, keeps the order.
TEST(wrapping_keeps_the_order) {
    start();
    for (int i = 0; i < 10; i++)
        put("abc\n");                           // 40 bytes through 16
    replay();
    CHECK_STR(out, "[... 24 bytes not shown ...]\nabc\nabc\nabc\nabc\n");
}

// One write of the buffer's size or more: only its end, and all held before it goes.
TEST(a_write_as_big_as_the_buffer) {
    start();
    put("old\n");
    put("0123456789abcdef");                    // exactly 16
    replay();
    // "old\n" ended a line: nothing more is skipped; no newline in what's left: shown as it is.
    CHECK_STR(out, "[... 4 bytes not shown ...]\n0123456789abcdef");
    start();
    put("old\n");
    put("0123456789abcdefXYZ\nend");            // 23: the last 16 kept
    replay();
    CHECK_STR(out, "[... 24 bytes not shown ...]\nend");   // 11 overwritten, 13 to the newline
}

// No newline at all in what is left after a cut: shown as it is, rather than nothing.
TEST(no_newline_left_is_shown_as_it_is) {
    start();
    put("aaaaaaaaaa");
    put("bbbbbbbbbb");                          // 20: 4 a's gone, mid-line
    replay();
    CHECK_STR(out, "[... 4 bytes not shown ...]\naaaaaabbbbbbbbbb");
}

// holdbuf_get(): the oldest bytes, a few at a time, across the wrap; the count of lost ones stays.
TEST(get_takes_the_oldest_across_the_wrap) {
    start();
    put("0123456789ab");                        // 12
    char b[16];
    CHECK_EQ(holdbuf_get(&h, b, 8), 8u);        // "01234567"
    CHECK(!memcmp(b, "01234567", 8));
    put("cdefghij");                            // wraps: start 8, len 12
    CHECK_EQ(holdbuf_get(&h, b, 5), 5u);
    CHECK(!memcmp(b, "89abc", 5));
    CHECK_EQ(holdbuf_get(&h, b, 16), 7u);       // only what is held
    CHECK(!memcmp(b, "defghij", 7));
    CHECK_EQ(holdbuf_get(&h, b, 16), 0u);
    CHECK_EQ(holdbuf_room(&h), 16u);
    put("0123456789abcdefXY");                  // 2 lost
    CHECK_EQ(holdbuf_get(&h, b, 4), 4u);
    CHECK(!memcmp(b, "2345", 4));
    CHECK_EQ(h.dropped, 2u);                    // for the caller to say
}

// holdbuf_move(): a wrapped buffer moves into a bigger one in order, and goes on from there.
TEST(move_into_a_bigger_buffer_keeps_the_order) {
    start();
    put("0123456789ab");
    char b[16];
    holdbuf_get(&h, b, 10);                     // start 10, "ab"
    put("cdefgh");                              // wraps: "abcdefgh" across the end
    static char big[32];
    holdbuf_move(&h, big, sizeof(big));
    CHECK_EQ(h.len, 8u);
    CHECK_EQ(holdbuf_room(&h), 24u);
    put("XYZ");
    replay();
    CHECK_STR(out, "abcdefghXYZ");
    static char none[8];
    start();
    holdbuf_move(&h, none, sizeof(none));       // empty: nothing to copy
    CHECK_EQ(holdbuf_room(&h), 8u);
}

TEST_MAIN(
    RUN(what_fits_comes_back_whole);
    RUN(overflow_keeps_the_newest_from_a_whole_line);
    RUN(overflow_cut_at_a_line_end);
    RUN(wrapping_keeps_the_order);
    RUN(a_write_as_big_as_the_buffer);
    RUN(no_newline_left_is_shown_as_it_is);
    RUN(get_takes_the_oldest_across_the_wrap);
    RUN(move_into_a_bigger_buffer_keeps_the_order);
)
