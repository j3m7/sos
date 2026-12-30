// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// files/unz.h against files/gz.h: the same output, end and error for every file in
// tests/data/archives, in pieces of many sizes. Run over src/files/unz.c and, as test_unz_late, over
// the stand-in that says "not yet" (tests/unz_late.c), so both keep unz.h's word.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/unz.h"

#include "test.h"

#define OUT_MAX (2u << 20)
static uint8_t in[1 << 20], want[OUT_MAX], got[OUT_MAX];
static size_t in_len;

static void load(const char *name) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: can't open\n", path);
        exit(1);
    }
    in_len = fread(in, 1, sizeof(in), f);
    fclose(f);
}

// What gz.c makes of `in`: its length in `want`, and the error or NULL.
static size_t by_gz(const char **error, bool *zeros) {
    gz_t g;
    CHECK(gz_init(&g));
    const uint8_t *p = in;
    size_t left = in_len, len = 0, made;
    bool ok = true;
    while (ok && (left || gz_pending(&g))) {
        ok = gz_feed(&g, &p, &left, want + len, sizeof(want) - len, &made);
        len += made;
    }
    if (ok)
        gz_finish(&g);
    *error = g.error;
    *zeros = g.trailing_zeros;
    gz_end(&g);
    return len;
}

// The same through `u`, `piece` bytes of input and `cap` of output a call. False: an answer that unz.h
// rules out, or a job that would never end.
static bool by_unz(unz_t *u, size_t piece, size_t cap, size_t *len) {
    size_t at = 0;
    *len = 0;
    for (unsigned calls = 0; at < in_len || unz_pending(u); calls++) {
        const uint8_t *p = in + at;
        size_t n = in_len - at < piece ? in_len - at : piece, left = n, made = 99;
        uint64_t used = u->used;
        unz_result_t r = unz_feed(u, &p, &left, got + *len, cap, &made);
        if (made > cap || left > n || p != in + at + (n - left) || calls > 3000000)
            return false;
        if (r == UNZ_WAIT && (made || left != n))
            return false;
        if ((r == UNZ_FAILED) != (u->error != NULL) || u->used < used || u->used > u->in_total)
            return false;
        at += n - left;
        *len += made;
        if (u->in_total != at || u->out_total != *len)
            return false;
        if (r == UNZ_FAILED)
            return !unz_pending(u) && !unz_finish(u) &&
                   unz_feed(u, &p, &left, got + *len, cap, &made) == UNZ_FAILED && !made;
        if (u->ended)
            return true;
    }
    return unz_finish(u) == (u->error == NULL);
}

static const char *const files[] = {
    "text.txt.gz", "name.txt.gz", "multi.gz", "zeros.gz", "random.bin.gz", "emptydata.gz", "junk.gz",
    "zerosjunk.gz", "badmember.gz", "badcrc.gz", "badlen.gz", "baddata.gz", "truncated.gz",
    "truncated-half.gz", "empty.gz", "notgz.gz", "zeros1m.gz",
};
#define FILES (sizeof(files) / sizeof(files[0]))

TEST(the_same_as_gz_for_every_file_and_size) {
    static const size_t pieces[] = {1, 7, 1000, 4096, 9000, 1 << 20};
    static const size_t caps[] = {1, 100, 1024, 4095, 4096, 9000};
    unz_t u;
    CHECK(unz_init(&u));                    // one for all, as gunzip has
    for (size_t f = 0; f < FILES; f++) {
        load(files[f]);
        const char *error;
        bool zeros;
        size_t want_len = by_gz(&error, &zeros), len;
        for (size_t k = 0; k < 36; k++) {
            size_t piece = pieces[k / 6], cap = caps[k % 6];
            if (cap == 1 && want_len > 100000)
                continue;                   // a million calls: the others show it
            CHECK(unz_reset(&u));
            bool kept = by_unz(&u, piece, cap, &len);
            bool good = kept && len == want_len && !memcmp(got, want, len) && u.trailing_zeros == zeros &&
                        !strcmp(u.error ? u.error : "", error ? error : "");
            CHECK(good);
            if (!good)
                fprintf(stderr, "  %s, pieces of %zu, room %zu: kept %d, %zu of %zu bytes, \"%s\" for \"%s\"\n",
                        files[f], piece, cap, kept, len, want_len, u.error ? u.error : "", error ? error : "");
        }
    }
    unz_end(&u);
    unz_end(&u);                            // twice is harmless
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
}

// Anywhere in a file the caller may start again or stop.
TEST(a_reset_and_an_end_at_any_call) {
    load("multi.gz");
    const char *error;
    bool zeros;
    size_t want_len = by_gz(&error, &zeros), len;
    unz_t u;
    for (int stop = 0; stop < 60; stop++) {
        CHECK(unz_init(&u));
        const uint8_t *p = in;
        size_t left = in_len, made;
        for (int i = 0; i < stop; i++)
            CHECK(unz_feed(&u, &p, &left, got, 100, &made) != UNZ_FAILED);
        CHECK(unz_reset(&u));
        CHECK(!u.in_total && !u.used && !u.out_total && !u.error && !u.ended);
        CHECK(by_unz(&u, 4096, 4096, &len));
        CHECK(!u.error && len == want_len && !memcmp(got, want, len));
        CHECK(unz_reset(&u));
        p = in;
        left = in_len;
        for (int i = 0; i < stop; i++)
            CHECK(unz_feed(&u, &p, &left, got, 100, &made) != UNZ_FAILED);
        unz_end(&u);
        CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    }
    unz_t never = {0};
    CHECK(!unz_reset(&never));
    unz_end(&never);
}

// Deflate data alone says where it ended, whatever was taken of what follows.
TEST(raw_data_says_how_much_it_used) {
    static const uint8_t abc[] = {0x4b, 0x4c, 0x4a, 0x06, 0x00, 'P', 'K'};
    memcpy(in, abc, sizeof(abc));
    in_len = sizeof(abc);
    unz_t u;
    CHECK(unz_init_raw(&u));
    CHECK(!unz_pending(&u));
    for (size_t piece = 1; piece <= in_len; piece++) {
        size_t len;
        CHECK(by_unz(&u, piece, 2, &len));
        CHECK(u.ended && !u.error && !unz_pending(&u) && unz_finish(&u));
        CHECK(len == 3 && !memcmp(got, "abc", 3));
        CHECK_EQ(u.used, 5);
        CHECK(unz_reset(&u) && !u.ended);
    }
    unz_end(&u);
}

TEST_MAIN(
    RUN(the_same_as_gz_for_every_file_and_size);
    RUN(a_reset_and_an_end_at_any_call);
    RUN(raw_data_says_how_much_it_used);
)
