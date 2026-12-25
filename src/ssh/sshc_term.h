// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What passes between the terminal and an interactive SSH session (docs/design/ssh-client.md §8).
// Plain C, host tested and fuzzed (tests/test_sshc_term.c, tests/fuzz/fuzz_sshc_term.c).

#ifndef SOS_SSHC_TERM_H
#define SOS_SSHC_TERM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/termtext.h"

// --- from the server: a filter that lets text and a fixed list of sequences through ---

#define SSHC_TERM_SEQ   64                      // a longer CSI sequence is dropped
// More than comes in may go out: what was held back from the last call.
#define SSHC_TERM_EXTRA (SSHC_TERM_SEQ + 8)

typedef struct {
    uint8_t state;
    bool alt, margins, insert, keypad;          // what a program there has set
    uint8_t modes;                              // the private ones not as sshc_term_reset() leaves them
    bool corner;                                // the last thing sent the cursor to the far corner
    bool size_asked;                            // and asked where it is; for the caller to clear
    bool line_start;                            // the last thing shown was a newline
    uint8_t len;                                // of seq
    char seq[SSHC_TERM_SEQ];                    // the sequence so far, held back until it is whole
    termtext_t text;
} sshc_term_t;

void sshc_term_init(sshc_term_t *t);
// `len` bytes from the server into `out`, which must hold len + SSHC_TERM_EXTRA. Returns how many
// are for the terminal; a sequence comes out whole or not at all. No question reaches the terminal,
// but one is told in t->size_asked: a program there that wants the window's size sends the cursor to
// the far corner and asks where it is (`ESC [ 999 ; 999 H  ESC [ 6 n`), which the client can answer.
size_t sshc_term_filter(sshc_term_t *t, const uint8_t *in, size_t len, char *out);
// Puts the terminal back, at the end of a session or for a pause in it; sshc_term_again() sets the
// modes again after one, on this terminal or another. (What is on the screen, its colours and
// margins with it, is the program's to draw again.)
#define SSHC_TERM_RESET 128
size_t sshc_term_reset(const sshc_term_t *t, char out[SSHC_TERM_RESET]);
size_t sshc_term_again(const sshc_term_t *t, char out[SSHC_TERM_RESET]);

// --- from the keyboard: "~." and the like at the start of a line ---

typedef enum {
    SSHC_KEY_SEND,                              // *n bytes in out (none: a '~' that waits)
    SSHC_KEY_LEAVE,                             // "~."
    SSHC_KEY_HELP,                              // "~?"
} sshc_key_action_t;

typedef struct {
    bool mid_line, tilde;
} sshc_esc_t;                                   // all zero to start: at the start of a line

sshc_key_action_t sshc_esc_feed(sshc_esc_t *e, char c, char out[2], size_t *n);

// --- the terminal's answer to "ESC [ 6 n", taken out of what is typed ---

#define SSHC_SIZE_MAX 12                        // "ESC [ 9999 ; 9999 R"

typedef struct {
    uint8_t len;
    char held[SSHC_SIZE_MAX];
} sshc_size_t;                                  // all zero to start

// True if c ends the answer (*rows, *cols). Else the *n bytes in `out` were typed after all.
bool sshc_size_feed(sshc_size_t *s, char c, char out[SSHC_SIZE_MAX], size_t *n, unsigned *rows,
                    unsigned *cols);

#endif
