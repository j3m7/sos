// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Is the card the one a question was about? `sd format` asks, and the card can be swapped
// before the answer (card detect is paused while it runs: #559). The card's
// CID (its identification register, read at initialization) is kept when the question is asked
// and compared after the card is read again. The questions, and `sd info`, also name the card by
// its CID and its size (the CSD's sector count), which need no volume or encryption header and
// so are there for a card that can't be opened (#663). Pure C, host-tested.

#ifndef SOS_CARDID_H
#define SOS_CARDID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CARDID_LEN 16

// The same card: both CIDs read (an all-zero one is "not read") and equal.
static inline bool cardid_same(const uint8_t asked[CARDID_LEN], const uint8_t now[CARDID_LEN]) {
    static const uint8_t none[CARDID_LEN];
    return memcmp(asked, none, CARDID_LEN) != 0 && memcmp(asked, now, CARDID_LEN) == 0;
}

// Room for cardid_text()'s and cardid_size_text()'s lines, NUL included.
#define CARDID_TEXT_MAX 96

// The CID as text: the product name, maker and OEM IDs, revision, serial number and date made,
// "SC32G (maker 0x03, OEM SD, rev 8.0), serial 0x1a2b3c4d, made 2023-05". Characters that aren't
// printable ASCII show as '?'. False, with "not read", for an all-zero CID.
bool cardid_text(const uint8_t cid[CARDID_LEN], char *out, size_t len);

// The CID as key=value words for a results line (`sd bench`): "cid_mid=0x03 cid_oem=SD
// cid_name=SC32G cid_rev=8.0 cid_psn=0x1a2b3c4d cid_date=2023-05". A blank, '=' or a character
// that isn't printable ASCII in a name shows as '_' (no word of it holds a space). An all-zero
// CID: "cid_mid=none". Room: CARDID_FIELDS_MAX.
#define CARDID_FIELDS_MAX 112
void cardid_fields(const uint8_t cid[CARDID_LEN], char *out, size_t len);

// A card's size in 512-byte sectors as text, in decimal GB (or MB below 1 GB) as card makers
// label them, then the sector count: "31.9 GB (62333952 sectors)". "unknown" for 0.
void cardid_size_text(uint64_t sectors, char *out, size_t len);

#endif
