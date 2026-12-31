// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/unz_pair.c: both sides of the exchange with the decoder on core 1, run against each other in an order that a fixed
// sequence of random numbers chooses. Every file of the corpus and files damaged at random give what gz.c gives in one call
// after the other: the same output, the same reason. Then a decoder that writes anything at all: core 0 never reads or writes
// outside (the sanitizers), never gives more than fits, and is done after a bounded number of calls.

#include <stdlib.h>

#include "files/gz.h"
#include "files/unz_pair.h"
#include "test.h"

typedef struct {
    uint8_t *data;
    size_t len;
} blob_t;

static uint32_t x = 2463534242u;
static uint32_t rnd(uint32_t n) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x % n;
}

static blob_t load(const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: can't open\n", path);
        exit(1);
    }
    blob_t b = {malloc(4u << 20), 0};
    b.len = fread(b.data, 1, 4u << 20, f);
    fclose(f);
    return b;
}

typedef struct {
    bool ok, zeros;
    const char *error;
    blob_t out;
    size_t used;
} result_t;

static void add(blob_t *b, const uint8_t *p, size_t n) {
    b->data = realloc(b->data, b->len + n + 1);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static result_t straight(const blob_t *in, bool raw) {
    result_t r = {0};
    gz_t g;
    CHECK(raw ? gz_init_raw(&g) : gz_init(&g));
    const uint8_t *p = in->data;
    uint8_t buf[UNZ_PIECE];
    bool fed = true;
    // Its input in the pieces the exchange has: what inflate() has made when it finds damage depends on them.
    for (size_t left = in->len; fed && (left || gz_pending(&g)) && g.state != GZ_ENDED;) {
        size_t n = left < UNZ_PIECE ? left : UNZ_PIECE, was = n, made;
        do {
            fed = gz_feed(&g, &p, &n, buf, sizeof buf, &made);
            add(&r.out, buf, made);
        } while (fed && (n || gz_pending(&g)) && g.state != GZ_ENDED);
        left -= was;
        (void)was;
    }
    r.used = (size_t)g.in_total;
    r.ok = fed && gz_finish(&g);
    r.zeros = g.trailing_zeros;
    r.error = r.ok ? NULL : g.error;
    gz_end(&g);
    return r;
}

typedef struct {
    unz_told_t *told;
    unz_says_t *says;
    void *window;
    uint32_t answers;                   // as the runner counts them
    bool waits;
    uint32_t word;
    unz_ask_t ask;
    unsigned calls;                     // the caller leaves after so many; 0: at the end
} pair_t;

static void open_pair(pair_t *p, bool raw) {
    *p = (pair_t){.told = calloc(1, sizeof *p->told), .says = calloc(1, sizeof *p->says), .window = calloc(1, GZ_WINDOW)};
    CHECK(unz_task_begin(p->says, p->window, raw));
    unz_ask_begin(&p->ask, p->told, p->says);
}

static void close_pair(pair_t *p) {
    free(p->told);
    free(p->says);
    free(p->window);
}

static void decoder(pair_t *p, unsigned steps) {
    while (steps--) {
        if (p->waits && p->told->word == p->word)
            return;
        p->waits = unz_task_step(p->says, p->told, &p->word) == UNZ_STEP_WAITS;
        p->answers += !p->waits;
    }
}

// The rest of a caller: `piece` of input at a time, 0: random; room of `cap`, 0: random.
static result_t paired(pair_t *p, const blob_t *in, size_t piece, size_t cap, bool raw) {
    result_t r = {0};
    size_t pos = 0;
    unz_ask_result_t got = UNZ_ASK_OK;
    unsigned idle = 0;
    while (got != UNZ_ASK_FAILED && !p->ask.ended && (pos < in->len || unz_ask_pending(&p->ask))) {
        if (p->calls && !--p->calls)
            break;
        decoder(p, rnd(4));
        size_t n = piece ? piece : 1 + rnd(9000), room = cap ? cap : 1 + rnd(6000), made;
        if (n > in->len - pos)
            n = in->len - pos;
        uint8_t *buf = malloc(room), *piece_of = malloc(n + 1);         // of just that length, for the sanitizer
        memcpy(piece_of, in->data + pos, n);
        const uint8_t *at = piece_of;
        size_t left = n;
        bool ring;
        got = unz_ask_feed(&p->ask, p->answers, p->waits && p->told->word == p->word, &at, &left, buf, room, &made, &ring);
        CHECK(made <= room);
        add(&r.out, buf, made);
        pos += n - left;
        CHECK(got != UNZ_ASK_WAIT || (!made && left == n));      // (it may have dropped an old answer, and ring)
        free(buf);
        free(piece_of);
        idle = got == UNZ_ASK_WAIT ? idle + 1 : 0;
        if (idle > 200) {
            CHECK(!"both wait for ever");
            break;
        }
    }
    r.ok = got != UNZ_ASK_FAILED && unz_ask_finish(&p->ask);
    r.zeros = p->ask.trailing_zeros;
    r.error = p->ask.error;
    r.used = (size_t)p->ask.used;
    CHECK_EQ(p->ask.out_total, r.out.len);
    CHECK(p->ask.used <= p->ask.in_total && p->ask.in_total == pos);
    (void)raw;
    return r;
}

static bool same(const char *what, const result_t *a, const result_t *b) {
    bool ok = a->ok == b->ok && a->out.len == b->out.len && (!a->out.len || !memcmp(a->out.data, b->out.data, a->out.len)) &&
              a->zeros == b->zeros && (a->ok || (b->error && !strcmp(a->error, b->error))) && (!a->ok || a->used == b->used);
    if (!ok)
        fprintf(stderr, "%s: ok %d %d, %zu %zu bytes, zeros %d %d, used %zu %zu, \"%s\" \"%s\"\n", what, a->ok, b->ok, a->out.len, b->out.len,
                a->zeros, b->zeros, a->used, b->used, a->error ? a->error : "", b->error ? b->error : "");
    return ok;
}

static const char *const files[] = {
    "text.txt.gz", "name.txt.gz", "multi.gz", "zeros.gz", "random.bin.gz", "emptydata.gz", "junk.gz", "zerosjunk.gz", "badmember.gz",
    "badcrc.gz", "badlen.gz", "baddata.gz", "truncated.gz", "truncated-half.gz", "empty.gz", "notgz.gz", "zeros1m.gz",
};
#define FILES (sizeof files / sizeof *files)

TEST(the_corpus) {
    static const size_t sizes[][2] = {{0, 0}, {0, 0}, {1, 0}, {4096, 4096}, {4095, 1024}, {4097, 4097}, {60000, 16384}, {0, 1}};
    for (unsigned i = 0; i < FILES; i++) {
        blob_t in = load(files[i]);
        result_t want = straight(&in, false);
        for (unsigned s = 0; s < sizeof sizes / sizeof *sizes; s++) {
            if (sizes[s][1] == 1 && want.out.len > 200000)
                continue;
            pair_t p;
            open_pair(&p, false);
            result_t got = paired(&p, &in, sizes[s][0], sizes[s][1], false);
            CHECK(same(files[i], &want, &got));
            free(got.out.data);
            close_pair(&p);
        }
        free(want.out.data);
        free(in.data);
    }
}

// One decoder for file after file, each left at any moment.
TEST(resets) {
    pair_t p;
    open_pair(&p, false);
    for (unsigned n = 0; n < 1500; n++) {
        const char *name = files[rnd(FILES - 1)];
        blob_t in = load(name), part = in;
        if (rnd(2)) {                   // not to its end: whatever it says, the next is right
            part.len = rnd((uint32_t)in.len + 1);
            p.calls = 1 + rnd(12);      // often with output unread, or read in part
            result_t got = paired(&p, &part, 0, 0, false);
            free(got.out.data);
            p.calls = 0;
        } else {
            result_t want = straight(&in, false), got = paired(&p, &in, 0, 0, false);
            CHECK(same(name, &want, &got));
            free(want.out.data);
            free(got.out.data);
        }
        decoder(&p, rnd(3));
        unz_ask_reset(&p.ask);
        if (!rnd(4))
            unz_ask_reset(&p.ask);
        free(in.data);
    }
    close_pair(&p);
}

TEST(damaged_at_random) {
    for (unsigned n = 0; n < 1500; n++) {
        blob_t in = load(rnd(2) ? "text.txt.gz" : "multi.gz");
        for (unsigned k = 1 + rnd(3); k; k--)
            in.data[rnd((uint32_t)in.len)] ^= (uint8_t)(1u << rnd(8));
        result_t want = straight(&in, false);
        pair_t p;
        open_pair(&p, false);
        result_t got = paired(&p, &in, UNZ_PIECE, 0, false);
        CHECK(same("damaged", &want, &got));
        close_pair(&p);
        free(want.out.data);
        free(got.out.data);
        free(in.data);
    }
}

// Deflate data alone, with something behind it: how much of the input was used says where it ended.
TEST(raw_data) {
    blob_t gz = load("text.txt.gz"), in = {gz.data + 10, gz.len - 10};
    result_t want = straight(&in, true);
    CHECK(want.ok && want.used < in.len);
    for (unsigned n = 0; n < 50; n++) {
        pair_t p;
        open_pair(&p, true);
        result_t got = paired(&p, &in, 0, 0, true);
        CHECK(same("raw", &want, &got));
        close_pair(&p);
        free(got.out.data);
    }
    free(want.out.data);
    free(gz.data);
}

// A megabyte of zeros is 1 KB: cut, it is all taken long before the output is out.
TEST(cut_with_output_held) {
    blob_t in = load("zeros1m.gz");
    const size_t len = in.len;
    unsigned held = 0;
    for (size_t cut = 1; cut < 40; cut++) {
        in.len = len - cut;
        result_t want = straight(&in, false);
        pair_t p;
        open_pair(&p, false);
        result_t got = paired(&p, &in, 0, 5000, false);
        CHECK(same("cut", &want, &got));
        close_pair(&p);
        gz_t g;
        CHECK(gz_init(&g));
        const uint8_t *at = in.data;
        size_t left = in.len, made;
        uint8_t buf[UNZ_PIECE];
        while (left && gz_feed(&g, &at, &left, buf, sizeof buf, &made))
            ;
        held += gz_pending(&g);
        gz_end(&g);
        free(want.out.data);
        free(got.out.data);
    }
    CHECK(held > 0);                    // or this shows nothing
    free(in.data);
}

// One answer after 100 bytes of input, true but for one thing.
TEST(each_lie_is_noticed) {
    static const struct {
        const char *what;
        unz_answer_t a;
        uint32_t answers;
        bool fine, reset;
        int off;                        // of its count of resets
    } rows[] = {
        {"for the input before, without a reset", {.used = 100, .made = 5}, 1, false, false, -1},
        {"for the input before a reset", {.used = 100, .made = 5}, 1, true, true, -1},
        {"true", {.used = 100, .made = 4096}, 1, true, false, 0},
        {"took some", {.used = 1}, 1, true, false, 0},
        {"made some", {.made = 1, .held = 1}, 1, true, false, 0},
        {"says it is damaged", {.state = UNZ_BROKEN, .reason = 1}, 1, false, false, 0},
        {"more output than fits", {.used = 100, .made = 4097}, 1, false, false, 0},
        {"more input than there is", {.used = 101, .made = 1}, 1, false, false, 0},
        {"nothing at all", {0}, 1, false, false, 0},
        {"nothing, and more to come", {.held = 1}, 1, false, false, 0},
        {"a state there isn't", {.used = 100, .state = 3}, 1, false, false, 0},
        {"over, and more to come", {.used = 100, .state = UNZ_AT_END, .held = 1}, 1, false, false, 0},
        {"three answers in two buffers", {.used = 1}, 3, false, false, 0},
        {"a reset's answer", {0}, 1, true, true, 0},
        {"output with a reset's answer", {.made = 1}, 1, false, true, 0},
        {"input with a reset's answer", {.used = 1}, 1, false, true, 0},
        {"an end with a reset's answer", {.state = UNZ_AT_END}, 1, false, true, 0},
    };
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
        pair_t p;
        open_pair(&p, false);
        uint8_t in[100] = {0}, out[UNZ_PIECE + 8];
        const uint8_t *at = in;
        size_t left = sizeof in, made;
        bool ring;
        CHECK(unz_ask_feed(&p.ask, 0, false, &at, &left, out, sizeof out, &made, &ring) == UNZ_ASK_OK && !left && ring);
        CHECK(unz_ask_feed(&p.ask, 0, false, &at, &left, out, sizeof out, &made, &ring) == UNZ_ASK_WAIT && !ring);
        if (rows[i].reset)
            unz_ask_reset(&p.ask);
        p.says->answer[0] = rows[i].a;
        p.says->answer[0].resets = p.told->resets + (uint32_t)rows[i].off;
        p.says->answer[1] = p.says->answer[0];
        unz_ask_result_t got = unz_ask_feed(&p.ask, rows[i].answers, false, &at, &left, out, sizeof out, &made, &ring);
        if ((got != UNZ_ASK_FAILED) != rows[i].fine)
            fprintf(stderr, "%s: %d, %s\n", rows[i].what, got, p.ask.error ? p.ask.error : "");
        CHECK((got != UNZ_ASK_FAILED) == rows[i].fine);
        close_pair(&p);
    }

    // For ever answers to the input before a reset: two there may be.
    {
        pair_t p;
        open_pair(&p, false);
        uint8_t in[100] = {0}, out[UNZ_PIECE];
        const uint8_t *at = in;
        size_t left = sizeof in, made;
        bool ring;
        unz_ask_feed(&p.ask, 0, false, &at, &left, out, sizeof out, &made, &ring);
        unz_ask_reset(&p.ask);
        for (uint32_t n = 1; n <= 3; n++) {
            unz_ask_result_t got = unz_ask_feed(&p.ask, n, false, &at, &left, out, sizeof out, &made, &ring);
            CHECK(got == (n < 3 ? UNZ_ASK_WAIT : UNZ_ASK_FAILED));
        }
        close_pair(&p);
    }

    // It has all words and waits though it owes an answer. With one of its answers unread it only seems so.
    for (unsigned unread = 0; unread < 2; unread++) {
        pair_t p;
        open_pair(&p, false);
        uint8_t in[100] = {0}, out[UNZ_PIECE];
        const uint8_t *at = in;
        size_t left = sizeof in, made;
        bool ring;
        CHECK(unz_ask_feed(&p.ask, 0, true, &at, &left, out, sizeof out, &made, &ring) == UNZ_ASK_OK);   // it had nothing to do
        p.says->answer[0] = (unz_answer_t){.used = 100, .made = 5};
        unz_ask_result_t got = unz_ask_feed(&p.ask, unread, true, &at, &left, out, sizeof out, &made, &ring);
        CHECK(got == (unread ? UNZ_ASK_OK : UNZ_ASK_FAILED));
        CHECK(unread || !strcmp(p.ask.error, UNZ_STOPPED));
        CHECK(unz_ask_feed(&p.ask, unread, true, &at, &left, out, sizeof out, &made, &ring) == got);    // and idle for as long as it likes
        close_pair(&p);
    }

    // More than the format can give: 100 bytes are at most 100 KB (and a little).
    pair_t p;
    open_pair(&p, false);
    uint8_t in[100] = {0}, out[UNZ_PIECE];
    const uint8_t *at = in;
    size_t left = sizeof in, made;
    bool ring;
    unz_ask_feed(&p.ask, 0, false, &at, &left, out, sizeof out, &made, &ring);
    unz_ask_result_t got = UNZ_ASK_OK;
    unsigned n = 0;
    while (got == UNZ_ASK_OK && n < 1000) {
        p.says->answer[n % 2] = (unz_answer_t){.made = UNZ_PIECE, .held = 1, .used = !n};
        got = unz_ask_feed(&p.ask, ++n, false, &at, &left, out, sizeof out, &made, &ring);
    }
    CHECK(got == UNZ_ASK_FAILED && n < 60);
    close_pair(&p);
}

TEST(a_decoder_that_writes_anything) {
    unsigned lost = 0;
    for (unsigned n = 0; n < 20000; n++) {
        pair_t p;
        open_pair(&p, false);
        uint8_t in[600] = {0}, out[300];
        for (unsigned k = 0; k < 60; k++) {
            unz_answer_t *a = &p.says->answer[rnd(2)];
            if (rnd(3))
                *a = (unz_answer_t){.resets = rnd(8) ? p.told->resets : rnd(3), .used = rnd(700), .made = rnd(5000),
                                    .state = (uint8_t)rnd(4), .held = (uint8_t)rnd(3), .reason = (uint8_t)rnd(256)};
            else
                for (unsigned i = 0; i < sizeof *a; i++)
                    ((uint8_t *)a)[i] = (uint8_t)rnd(256);
            p.answers += rnd(2);
            const uint8_t *at = in;
            size_t left = rnd(sizeof in), was = left, made;
            bool ring;
            unz_ask_result_t got = unz_ask_feed(&p.ask, p.answers, false, &at, &left, out, 1 + rnd(sizeof out), &made, &ring);
            CHECK(made <= sizeof out && left <= was && at == in + (was - left));
            CHECK(p.ask.used <= p.ask.in_total);
            if (got == UNZ_ASK_FAILED) {
                CHECK(p.ask.error && !unz_ask_pending(&p.ask) && !unz_ask_finish(&p.ask));
                lost++;
                break;
            }
            if (!rnd(20))
                unz_ask_reset(&p.ask);
        }
        close_pair(&p);
    }
    CHECK(lost > 10000);
}

TEST_MAIN(
    RUN(the_corpus);
    RUN(resets);
    RUN(damaged_at_random);
    RUN(raw_data);
    RUN(cut_with_output_held);
    RUN(each_lie_is_noticed);
    RUN(a_decoder_that_writes_anything);
)
