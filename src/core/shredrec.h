// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The record that carries a `shred` across restarts (docs/security/shred.md §4 and §5): written into a flash
// sector of its own before anything is destroyed. At every start a record that counts sends the board
// back to finish.
//
// Someone with a cable can write flash. So on a board with a root secret in OTP the record counts only
// with an HMAC under a key from that secret, over what was asked for too. When the secret is gone
// there is nothing left to check it with, and OTP says that a shred was under way.
//
// Pure C over wolfCrypt: unit tested on the host.

#ifndef SOS_SHREDREC_H
#define SOS_SHREDREC_H

#include <stdbool.h>
#include <stdint.h>

#include "core/roototp.h"

#define SHREDREC_LEN     256            // a flash page
#define SHREDREC_KEY_LEN 32

#define SHRED_LOCK 1u                   // the board never starts again
#define SHRED_FULL 2u                   // every sector of the card overwritten

// `key`: KEYPROV_SHRED's. False if it couldn't be made.
bool shredrec_make(uint8_t out[SHREDREC_LEN], unsigned flags, const uint8_t key[SHREDREC_KEY_LEN]);

// Is there a whole record? *flags says what was asked for. This says nothing of who wrote it.
bool shredrec_whole(const uint8_t rec[SHREDREC_LEN], unsigned *flags);

// Early in a start, before there is crypto: could this be one? *flags as in the record, unchecked.
bool shredrec_looks(const uint8_t *rec, unsigned *flags);

typedef struct {
    bool otp_secret;                    // a root secret in OTP is in use
    bool console_only;
    const uint8_t *key;                 // KEYPROV_SHRED's; NULL if there is no root secret
} shredrec_board_t;

// Does the record count on this board? It must be whole; then:
//   a secret in OTP                    its HMAC is right
//   console-only, no usable secret     OTP says so: the last page that holds something was shredded,
//                                      or partly, or holds a new secret that was cut short
//                                      before its page was locked
//   open, no secret in OTP             always
bool shredrec_counts(const uint8_t rec[SHREDREC_LEN], const shredrec_board_t *board,
                     const roototp_reader_t *otp);

#endif
