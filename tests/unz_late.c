// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// files/unz.h as the decoder on core 1 will answer (docs/design/service-places.md §2), without a
// core 1: gz.c behind one input and two output buffers of 4 KB, which gets on only at some calls,
// chosen by a fixed sequence of random numbers, now and then after a long time. Linked in unz.c's place
// (sos_late_twin(), tests/CMakeLists.txt), it shows that a caller takes "not yet" neither for the
// end nor for damage, waits for core 1 before it asks again, and gives every decoder back.

#include "unz_late.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/loopwake.h"
#include "files/unz.h"

#define PIECE 4096u

typedef struct {
    uint8_t out[PIECE];
    size_t len, given;
    size_t used;                        // of the input
    bool last;                          // the end or an error is behind this output
} answer_t;

typedef struct late {
    struct late *next;
    unz_t *u;                           // whose
    uint8_t in[PIECE];
    size_t in_len, in_at;               // in[in_at..in_len): not used by the decoder yet
    size_t in_told;                     // of in_len: used, as the caller's side knows
    answer_t answer[2];                 // [first] is the next, `n` of them unread
    unsigned first, n;
    bool over;                          // the decoder has said its last
    bool telling;                       // the end or an error is still to be told
    bool reset_owed;                    // the answer to a reset
    unsigned hold;                      // calls for which nothing moves
    bool said_wait;                     // the last answer was "not yet", and no wait came since
} late_t;

static late_t *all;
static unsigned waits, live, stuck, lose;

void unz_late_stuck(unsigned calls) { stuck = calls; }
void unz_late_lose(unsigned feeds) { lose = feeds; }

void unz_late_waits(uint32_t classes) {
    if (classes & WAKE_CORE1)
        for (late_t *l = all; l; l = l->next)
            l->said_wait = false;
}

// At the program's end: every decoder given back, and "not yet" said at all.
static __attribute__((destructor)) void check_end(void) {
    if (!live && waits)
        return;
    fprintf(stderr, "unz_late: %u decoders left, %u times \"not yet\"\n", live, waits);
    _exit(1);
}

#define SEED 2463534242u
static uint32_t x = SEED;

static unsigned one_in(unsigned n) {    // xorshift
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x % n == 0;
}

static __attribute__((noreturn)) void wrong(const char *what) {
    fprintf(stderr, "unz_late: %s\n", what);
    abort();
}

static late_t *of(const unz_t *u) {
    late_t *l = all;
    while (l && l->u != u)
        l = l->next;
    return l;
}

// The decoder's side: one answer, if a buffer is free and there is something to do.
static void decode(late_t *l) {
    gz_t *g = &l->u->gz;
    if (l->over || l->n == 2 || (l->in_at == l->in_len && !gz_pending(g)))
        return;
    answer_t *a = &l->answer[(l->first + l->n++) % 2];
    const uint8_t *in = l->in + l->in_at;
    size_t left = l->in_len - l->in_at;
    bool ok = gz_feed(g, &in, &left, a->out, sizeof(a->out), &a->len);
    a->used = l->in_len - left - l->in_at;
    a->given = 0;
    a->last = l->over = !ok || g->state == GZ_ENDED;
    l->in_at = l->in_len - left;
}

static void forget(late_t *l) {
    l->in_len = l->in_at = l->in_told = 0;
    l->n = 0;
    l->over = l->telling = l->said_wait = false;
}

static void clear(unz_t *u) {
    u->ended = u->trailing_zeros = false;
    u->in_total = u->used = u->out_total = 0;
    u->error = NULL;
}

static void tell(late_t *l) {
    l->telling = false;
    l->u->error = l->u->gz.error;
    l->u->trailing_zeros = l->u->gz.trailing_zeros;
    l->u->ended = !l->u->error;
}

static bool start(unz_t *u, bool raw) {
    if (of(u))
        wrong("started twice");
    clear(u);
    if (!(raw ? gz_init_raw(&u->gz) : gz_init(&u->gz))) {
        u->error = u->gz.error;
        return false;
    }
    if (!all)
        x = SEED;                       // a command run again takes the same steps
    late_t *l = calloc(1, sizeof(*l));
    if (!l)
        abort();
    l->u = u;
    l->next = all;
    all = l;
    live++;
    return true;
}

size_t unz_heap_sram(void) { return gz_heap_sram(); }
bool unz_init(unz_t *u) { return start(u, false); }
bool unz_init_raw(unz_t *u) { return start(u, true); }
bool unz_init_apart(unz_t *u, const struct shell *sh, const char *cmd) {
    (void)sh, (void)cmd;
    return start(u, false);
}
size_t unz_heap_apart(void) { return unz_heap_sram(); }

unz_result_t unz_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap,
                      size_t *out_len) {
    *out_len = 0;
    late_t *l = of(u);
    if (!l && !u->error)
        wrong("fed without a start");
    if (!out_cap)
        wrong("no room for output");
#ifndef UNZ_LATE_NO_WAIT                // (http_read()'s callers wait, not http.c)
    if (l && l->said_wait)
        wrong("asked again without a wait for core 1");
#endif
    if (u->error)
        return UNZ_FAILED;
    if (u->ended)
        return UNZ_OK;
    if (lose && !--lose) {
        u->error = "the decoder was stopped";
        return UNZ_FAILED;
    }
    bool moves = !l->hold && !stuck, was_owed = l->reset_owed;
    if (l->hold)
        l->hold--;
    if (stuck)
        stuck--;
    if (moves) {
        l->reset_owed = false;
        for (unsigned i = one_in(3) ? 0 : one_in(2) ? 1 : 2; i; i--)
            decode(l);
        if (one_in(8))
            l->hold = one_in(16) ? 300 : 3;
    }
    bool got_on = false;
    while (l->n && !*out_len) {
        answer_t *a = &l->answer[l->first];
        size_t n = a->len - a->given < out_cap ? a->len - a->given : out_cap;
        memcpy(out, a->out + a->given, n);
        a->given += n;
        *out_len = n;
        u->out_total += n;
        if (a->given < a->len)
            break;
        u->used += a->used;             // read whole: the buffer goes back
        l->in_told += a->used;
        l->telling = a->last;
        memset(a, 0xa5, sizeof(*a));
        l->first ^= 1;
        l->n--;
        got_on = true;
    }
    if (l->telling && (!*out_len || one_in(2))) {
        tell(l);
        if (u->error)
            return UNZ_FAILED;
        return UNZ_OK;
    }
    if (got_on && one_in(4))            // an empty answer read, the input left for the next call
        return UNZ_OK;
    if (moves && was_owed && one_in(2))     // the reset's answer
        return UNZ_OK;
    if (*in_len && l->in_told == l->in_len && !l->reset_owed && !l->telling) {
        size_t n = *in_len < PIECE ? *in_len : PIECE;
        memcpy(l->in, *in, n);
        *in += n;
        *in_len -= n;
        l->in_len = n;
        l->in_at = l->in_told = 0;
        u->in_total += n;
        got_on = true;
    }
    if (*out_len || got_on || (!*in_len && !unz_pending(u)))
        return UNZ_OK;
    waits++;
    l->said_wait = true;
    return UNZ_WAIT;
}

bool unz_pending(const unz_t *u) {
    late_t *l = of(u);
    if (!l || u->error || u->ended)
        return false;
    return l->reset_owed || l->telling || l->n || l->in_told < l->in_len || gz_pending(&u->gz);
}

bool unz_finish(unz_t *u) {
    if (unz_pending(u))
        wrong("the end asked for with something still to come");
    if (u->error)
        return false;
    bool ok = gz_finish(&u->gz);
    u->trailing_zeros = u->gz.trailing_zeros;
    u->error = u->gz.error;
    return ok;
}

bool unz_reset(unz_t *u) {
    late_t *l = of(u);
    if (!l || (u->error && !strcmp(u->error, "the decoder was stopped")))
        return false;
    if (!gz_reset(&u->gz))
        wrong("no reset");
    forget(l);
    clear(u);
    l->reset_owed = one_in(2);
    return true;
}

void unz_end(unz_t *u) {
    for (late_t **p = &all; *p; p = &(*p)->next)
        if ((*p)->u == u) {
            late_t *l = *p;
            *p = l->next;
            free(l);
            live--;
            break;
        }
    gz_end(&u->gz);
}
