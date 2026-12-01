// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Is the card the one a question was about? `sd format` and `sd check fix` ask, and the card
// can be swapped before the answer (card detect is paused while they run: #559). The card's
// CID (its identification register, read at initialization) is kept when the question is asked
// and compared after the card is read again. Pure C, host-tested.

#ifndef SOS_CARDID_H
#define SOS_CARDID_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CARDID_LEN 16

// The same card: both CIDs read (an all-zero one is "not read") and equal.
static inline bool cardid_same(const uint8_t asked[CARDID_LEN], const uint8_t now[CARDID_LEN]) {
    static const uint8_t none[CARDID_LEN];
    return memcmp(asked, none, CARDID_LEN) != 0 && memcmp(asked, now, CARDID_LEN) == 0;
}

#endif
