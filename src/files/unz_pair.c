// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See unz_pair.h.

#include "files/unz_pair.h"

#include <string.h>

#define fence() __atomic_thread_fence(__ATOMIC_SEQ_CST)

// Why data is damaged: a number crosses, and core 0 has the text. gz.c's own words and zlib's (inflate.c).
static const char *const reasons[] = {
    NULL, "corrupt data", "empty file", "unexpected end of file", "not in gzip format", "trailing garbage after the data",
    "CRC error: the data is corrupt", "length error: the data is corrupt", "out of memory",
    "incorrect header check", "unknown compression method", "invalid window size", "unknown header flags set", "header crc mismatch",
    "invalid block type", "invalid stored block lengths", "too many length or distance symbols", "invalid code lengths set",
    "invalid bit length repeat", "invalid code -- missing end-of-block", "invalid literal/lengths set", "invalid distances set",
    "invalid literal/length code", "invalid distance code", "invalid distance too far back",
};
#define REASONS (sizeof reasons / sizeof *reasons)

static uint8_t number_of(const char *why) {
    for (unsigned i = 1; i < REASONS; i++)
        if (!strcmp(reasons[i], why))
            return (uint8_t)i;
    return 1;
}

static const char *text_of(uint8_t n) {
    return n && n < REASONS ? reasons[n] : reasons[1];
}

// --- the decoder's side ------------------------------------------------------------------------------

bool unz_task_begin(unz_says_t *says, void *window, bool raw) {
    return gz_init_in(&says->gz, raw, window, says->state, sizeof says->state);
}

unz_step_t unz_task_step(unz_says_t *s, const unz_told_t *told, uint32_t *word) {
    *word = told->word;                 // first: what comes after this look ends the wait
    fence();
    if (s->answers - told->taken >= 2)
        return UNZ_STEP_WAITS;
    unz_answer_t *a = &s->answer[s->answers % 2];
    uint8_t *out = s->out[s->answers % 2];
    if (s->over)
        return UNZ_STEP_WAITS;
    if (told->in_no != s->in_no) {
        s->in_no = told->in_no;
        s->in_len = told->in_len;
        s->in_at = 0;
    }
    size_t left = s->in_len - s->in_at, made;
    if (!left && !gz_pending(&s->gz))
        return UNZ_STEP_WAITS;
    const uint8_t *in = told->in + s->in_at;
    bool ok = gz_feed(&s->gz, &in, &left, out, UNZ_PIECE, &made);
    size_t used = s->in_len - left - s->in_at;
    s->in_at += used;
    *a = (unz_answer_t){.used = (uint32_t)used, .made = (uint32_t)made,
                        .state = !ok ? UNZ_BROKEN : s->gz.state == GZ_ENDED ? UNZ_AT_END : UNZ_GOES_ON,
                        .held = ok && gz_pending(&s->gz), .zeros = s->gz.trailing_zeros};
    s->over = a->state != UNZ_GOES_ON;
    if (!ok) {
        a->reason = number_of(s->gz.error);
    } else if (!s->over) {
        gz_t end = s->gz;               // may the input end here? gz_finish() writes its answer into it
        a->reason = gz_finish(&end) ? 0 : number_of(end.error);
    }
    fence();
    s->answers++;
    return UNZ_STEP_ANSWERED;
}

// --- core 0's side -----------------------------------------------------------------------------------

void unz_ask_begin(unz_ask_t *a, unz_told_t *told, const unz_says_t *says, bool raw) {
    *a = (unz_ask_t){.told = told, .says = says, .raw = raw};
}

static void word(unz_ask_t *a, bool *ring) {
    fence();
    a->told->word = a->told->word + 1;
    fence();
    *ring = true;
}

void unz_ask_lost(unz_ask_t *a, const char *why) {
    a->error = why;
    a->lost = true;
}

// The next answer, copied and looked at. False: it can't be true.
static bool look(unz_ask_t *a) {
    fence();
    memcpy(&a->now, &a->says->answer[a->read % 2], sizeof a->now);
    const unz_answer_t *n = &a->now;
    if (n->made > UNZ_PIECE || n->used > a->in_len - a->in_used || n->held > 1 ||
        a->out_total + n->made > (a->used + n->used + 64) * 1032u)      // more than the format can give
        return false;
    switch (n->state) {
    case UNZ_GOES_ON:
        // It went as far as it could: until the buffer was full or the input used. So there is an end to the answers that a
        // piece of input can have. After a full buffer it may have done the rest before it saw the new input.
        if (n->made == UNZ_PIECE)
            return true;
        return !n->held && (a->held || (n->used && n->used == a->in_len - a->in_used));
    case UNZ_AT_END:
        return a->raw && !n->held;      // of gzip data the input's end is the end
    case UNZ_BROKEN:
        return !n->held;
    default:
        return false;
    }
}

unz_ask_result_t unz_ask_feed(unz_ask_t *a, uint32_t answers, bool waits, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap,
                              size_t *out_len, bool *ring) {
    *out_len = 0;
    *ring = false;
    if (a->error)
        return UNZ_ASK_FAILED;
    if (a->ended)
        return UNZ_ASK_OK;
    bool on = false;
    if (answers - a->read > 2) {
        unz_ask_lost(a, UNZ_STOPPED);
        return UNZ_ASK_FAILED;
    }
    while (!a->telling && *out_len < out_cap && (a->reading || answers != a->read)) {
        if (!a->reading) {
            if (!look(a)) {
                unz_ask_lost(a, UNZ_STOPPED);
                return UNZ_ASK_FAILED;
            }
            a->reading = true;
            a->at = 0;
        }
        size_t n = a->now.made - a->at;
        if (n > out_cap - *out_len)
            n = out_cap - *out_len;
        memcpy(out + *out_len, a->says->out[a->read % 2] + a->at, n);
        a->at += n;
        *out_len += n;
        a->out_total += n;
        if (a->at < a->now.made)
            break;
        a->reading = false;
        fence();
        a->told->taken = ++a->read;     // the buffer goes back
        word(a, ring);
        on = true;
        a->in_used += a->now.used;
        a->used += a->now.used;
        a->held = a->now.held;
        a->reason = a->now.reason;
        a->trailing_zeros = a->now.zeros;
        a->telling = a->now.state != UNZ_GOES_ON;
    }
    if (a->telling) {
        a->telling = false;
        if (a->now.state == UNZ_BROKEN) {
            a->error = text_of(a->reason);
            return UNZ_ASK_FAILED;
        }
        a->ended = true;
        return UNZ_ASK_OK;
    }
    if (*in_len && a->in_used == a->in_len) {
        size_t n = *in_len < UNZ_PIECE ? *in_len : UNZ_PIECE;
        memcpy(a->told->in, *in, n);
        *in += n;
        *in_len -= n;
        a->in_len = n;
        a->in_used = 0;
        a->in_total += n;
        a->told->in_len = (uint32_t)n;
        fence();
        a->told->in_no = a->told->in_no + 1;
        word(a, ring);
        on = true;
    }
    if (on || *out_len || (!*in_len && !unz_ask_pending(a)))
        return UNZ_ASK_OK;
    // It owes an answer. It has all words, nothing of it is unread, and it waits: so would both, for ever.
    if (waits && !*ring && answers == a->read) {
        unz_ask_lost(a, UNZ_STOPPED);
        return UNZ_ASK_FAILED;
    }
    return UNZ_ASK_WAIT;
}

bool unz_ask_pending(const unz_ask_t *a) {
    if (a->error || a->ended)
        return false;
    return a->reading || a->telling || a->held || a->in_used < a->in_len;
}

bool unz_ask_finish(unz_ask_t *a) {
    if (a->error)
        return false;
    if (a->ended)
        return true;
    if (!a->in_total)
        a->error = "empty file";
    else if (a->reason)
        a->error = text_of(a->reason);
    return !a->error;
}
