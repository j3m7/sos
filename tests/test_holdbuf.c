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

TEST_MAIN(
    RUN(what_fits_comes_back_whole);
    RUN(overflow_keeps_the_newest_from_a_whole_line);
    RUN(overflow_cut_at_a_line_end);
    RUN(wrapping_keeps_the_order);
    RUN(a_write_as_big_as_the_buffer);
    RUN(no_newline_left_is_shown_as_it_is);
)
