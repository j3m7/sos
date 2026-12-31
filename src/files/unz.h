// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// unz: the decoder as the commands use it (docs/design/service-places.md §2). It is files/gz.h
// under new names, with one new answer, "not yet" (UNZ_WAIT), for a decoder that works beside its
// caller. The one here decodes in the call and never says so; tests/unz_late.c does, at random.
//
// A caller feeds it while it has input or unz_pending() is true, and only then takes the input's
// end for the data's: unz_finish(). At UNZ_WAIT it ends its step and waits for WAKE_CORE1, with a
// time limit, and for whatever else it has to see meanwhile.

#ifndef SOS_UNZ_H
#define SOS_UNZ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/gz.h"

typedef enum {
    UNZ_OK,         // it got on (perhaps only inside), or there was nothing to do: call again while
                    // there is input or unz_pending()
    UNZ_WAIT,       // not yet: nothing taken, nothing made, and WAKE_CORE1 comes when it has got on
    UNZ_FAILED,     // unz_t.error says why. What was made before it has been given out, by this
                    // call at the latest (*out_len), and every later call says the same
} unz_result_t;

typedef struct {
    // The caller may read these. `ended`, `trailing_zeros` and `error` change only once the caller has
    // had all output from before; the totals count as input is taken and output given.
    bool ended;             // unz_init_raw(): the data's end was found; nothing more is taken
    bool trailing_zeros;    // gz_t.trailing_zeros
    uint64_t in_total;      // input bytes taken from the caller
    uint64_t used;          // of them, used by the decoder: less, when `ended`, if data follows the end
    uint64_t out_total;     // output bytes given to the caller
    const char *error;      // what is wrong (static text), or NULL
    // unz.c's own
    gz_t gz;
    struct unz_apart *apart;    // files/unz_apart.c's: the decoder works on core 1
} unz_t;

// The SRAM a decoder needs now: what a caller's admission check asks for.
size_t unz_heap_sram(void);

// Start a decoder, with all the heap it takes. False (u->error) if there wasn't enough. u must stay
// where it is until unz_end().
bool unz_init(unz_t *u);
// The same for deflate data with no gzip header or trailer (gz_init_raw()).
bool unz_init_raw(unz_t *u);

// The same as unz_init(), but on the Plus 2 W the decoder is a service on core 1, without privilege, for `sh`'s command `cmd`
// (docs/design/service-places.md): whatever a file does to it ends that command alone. On the Pico 2 W it is unz_init().
struct shell;
bool unz_init_apart(unz_t *u, const struct shell *sh, const char *cmd);
size_t unz_heap_apart(void);    // as unz_heap_sram(), for this one

// Give input and take output, as gz_feed(): advances *in and *in_len past what was taken, and sets
// *out_len to what was made (out_cap at least 1). It may take only part of the input, or all of it and
// make its output in later calls.
unz_result_t unz_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap,
                      size_t *out_len);

// Something is still to come out of the input already taken: output, an end or an error. Call
// unz_feed(), with no input if there is none, until it is false.
bool unz_pending(const unz_t *u);

// The input has ended, and unz_pending() is false: true if the data ended cleanly there, else false
// with u->error set.
bool unz_finish(unz_t *u);

// Start again with a new input, keeping the heap. At any time, after an error too. False if there
// is no decoder any more (u->error stays) or never was, and always for unz_init_apart()'s, which is for one
// input (what one file did to it must not reach the next): unz_end(), then a new one.
bool unz_reset(unz_t *u);

// Give the decoder back, at any time. Safe after a failed unz_init() and more than once.
void unz_end(unz_t *u);

#endif
