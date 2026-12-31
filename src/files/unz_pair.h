// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The exchange between a command on core 0 and the decoder that works for it on core 1 (docs/design/service-places.md §2.1).
// Both sides, pure C: what rings, waits and holds the memory is the caller's (tests/test_unz_pair.c runs one against
// the other in any order).
//
// Core 0 gives input, and buffers back; each such change is a word, and it counts its words. The decoder writes answers, each
// with up to 4 KB of output, into two buffers in turn, and waits for the next word when it has nothing to do. It can't write
// what core 0 tells it, and core 0 believes nothing it reads from the decoder: it copies an answer once and looks at the copy.

#ifndef SOS_UNZ_PAIR_H
#define SOS_UNZ_PAIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/gz.h"

#define UNZ_STOPPED "damaged (the decoder was stopped)"
#define UNZ_PIECE 4096u
#define UNZ_STATE (9u * 1024u)          // zlib's own memory but the window: 7 KB, two pieces

typedef struct {                        // core 0 writes it, the decoder reads it
    volatile uint32_t word;             // how many words there were
    volatile uint32_t resets;
    volatile uint32_t in_no, in_len;    // the input's number: another one than before is new input
    volatile uint32_t taken;            // so many answers have been read, and their buffers are free
    uint8_t in[UNZ_PIECE];
} unz_told_t;

typedef enum { UNZ_GOES_ON, UNZ_AT_END, UNZ_BROKEN } unz_state_t;

typedef struct {
    uint32_t resets;                    // of which input: after so many resets
    uint32_t used, made;                // bytes of the input since the answer before, and of the output
    uint8_t state;                      // unz_state_t
    uint8_t held;                       // more comes without new input
    uint8_t zeros;
    uint8_t reason;                     // UNZ_BROKEN: why. Else 0, or why the input may not end here
} unz_answer_t;

typedef struct {                        // the decoder writes it, core 0 reads `answer` and `out`
    unz_answer_t answer[2];
    uint8_t out[2][UNZ_PIECE];
    // The decoder's own.
    uint32_t answers, resets, in_no;
    size_t in_len, in_at;
    bool over;
    gz_t gz;
    _Alignas(8) uint8_t state[UNZ_STATE];
} unz_says_t;

// --- the decoder's side ------------------------------------------------------------------------------

typedef enum { UNZ_STEP_ANSWERED, UNZ_STEP_WAITS } unz_step_t;

// `says` is zero and stays where it is, `window` has GZ_WINDOW bytes. False: UNZ_STATE is too small (a bug).
bool unz_task_begin(unz_says_t *says, void *window, bool raw);
// One answer written, or nothing to do: then until `told->word` isn't *word any more.
unz_step_t unz_task_step(unz_says_t *says, const unz_told_t *told, uint32_t *word);

// --- core 0's side -----------------------------------------------------------------------------------

typedef struct {
    // As unz_t's.
    bool ended, trailing_zeros;
    uint64_t in_total, used, out_total;
    const char *error;

    unz_told_t *told;
    const unz_says_t *says;
    uint32_t read;                      // answers read whole
    unz_answer_t now;                   // the one being read: a copy, checked
    size_t at;                          // of its output
    bool reading, reset_owed, held, telling;
    bool lost;                          // the error is the decoder's, not the data's: it is of no use any more
    uint8_t reason, old;                // `old`: answers dropped since the last reset
    size_t in_len, in_used;
} unz_ask_t;

typedef enum { UNZ_ASK_OK, UNZ_ASK_WAIT, UNZ_ASK_FAILED } unz_ask_result_t;

void unz_ask_begin(unz_ask_t *a, unz_told_t *told, const unz_says_t *says);
// As unz_feed(). `answers`: how many the decoder has given, by the runner's count, and `waits`: before that count was read it
// waited for the word after the last one given. *ring: core 0 has given a word.
unz_ask_result_t unz_ask_feed(unz_ask_t *a, uint32_t answers, bool waits, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap,
                              size_t *out_len, bool *ring);
bool unz_ask_pending(const unz_ask_t *a);
bool unz_ask_finish(unz_ask_t *a);
void unz_ask_reset(unz_ask_t *a);       // a word: ring
// The decoder is gone, or can't be believed.
void unz_ask_lost(unz_ask_t *a, const char *why);

#endif
