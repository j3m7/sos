// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card's identity and size as text: see cardid.h.

#include "files/cardid.h"

#include <stdio.h>

// Bits msb..lsb (127 the highest) of the register, which is sent most significant byte first.
static uint32_t bits(const uint8_t r[CARDID_LEN], unsigned msb, unsigned lsb) {
    uint32_t v = 0;
    for (unsigned b = msb + 1; b-- > lsb;)
        v = v << 1 | (((uint32_t)r[(CARDID_LEN - 1) - b / 8] >> (b % 8)) & 1u);
    return v;
}

static char shown(uint8_t c) {
    return c >= 0x20 && c < 0x7f ? (char)c : '?';
}

bool cardid_text(const uint8_t cid[CARDID_LEN], char *out, size_t len) {
    static const uint8_t none[CARDID_LEN];
    if (!memcmp(cid, none, CARDID_LEN)) {
        snprintf(out, len, "not read");
        return false;
    }
    // CID fields (SD Physical Layer spec, table 5-2): MID [127:120], OID [119:104] (2 ASCII),
    // PNM [103:64] (5 ASCII), PRV [63:56] (BCD n.m), PSN [55:24], MDT [19:8] (year from 2000
    // [19:12], month [11:8]).
    char name[6], oem[3];
    for (int i = 0; i < 5; i++)
        name[i] = shown(cid[3 + i]);
    int n = 5;
    while (n > 0 && name[n - 1] == ' ')
        n--;                                // product names are padded with spaces
    name[n] = '\0';
    oem[0] = shown(cid[1]);
    oem[1] = shown(cid[2]);
    oem[2] = '\0';
    unsigned month = bits(cid, 11, 8);
    snprintf(out, len, "%s (maker 0x%02x, OEM %s, rev %u.%u), serial 0x%08lx, made %u-%02u",
             n ? name : "?", (unsigned)bits(cid, 127, 120), oem, (unsigned)bits(cid, 63, 60),
             (unsigned)bits(cid, 59, 56), (unsigned long)bits(cid, 55, 24),
             (unsigned)(2000 + bits(cid, 19, 12)), month);
    return true;
}

void cardid_size_text(uint64_t sectors, char *out, size_t len) {
    if (!sectors) {
        snprintf(out, len, "unknown");
        return;
    }
    uint64_t bytes = sectors * 512;
    if (bytes >= 1000000000ull)
        snprintf(out, len, "%llu.%llu GB (%llu sectors)",
                 (unsigned long long)(bytes / 1000000000ull),
                 (unsigned long long)(bytes % 1000000000ull / 100000000ull),
                 (unsigned long long)sectors);
    else
        snprintf(out, len, "%llu MB (%llu sectors)", (unsigned long long)(bytes / 1000000ull),
                 (unsigned long long)sectors);
}

// A character of a CID's text for a key=value word: printable ASCII but not blank and not '='.
static char word_char(uint8_t c) {
    return c > 0x20 && c < 0x7f && c != '=' ? (char)c : '_';
}

void cardid_fields(const uint8_t cid[CARDID_LEN], char *out, size_t len) {
    static const uint8_t none[CARDID_LEN];
    if (!memcmp(cid, none, CARDID_LEN)) {
        snprintf(out, len, "cid_mid=none");
        return;
    }
    char name[6], oem[3];
    for (int i = 0; i < 5; i++)
        name[i] = word_char(cid[3 + i]);
    int n = 5;
    while (n > 0 && name[n - 1] == '_' && cid[3 + n - 1] == ' ')
        n--;                                // the name's padding is not part of it
    name[n] = '\0';
    oem[0] = word_char(cid[1]);
    oem[1] = word_char(cid[2]);
    oem[2] = '\0';
    snprintf(out, len, "cid_mid=0x%02x cid_oem=%s cid_name=%s cid_rev=%u.%u cid_psn=0x%08lx "
                       "cid_date=%u-%02u",
             (unsigned)bits(cid, 127, 120), oem, n ? name : "?", (unsigned)bits(cid, 63, 60),
             (unsigned)bits(cid, 59, 56), (unsigned long)bits(cid, 55, 24),
             (unsigned)(2000 + bits(cid, 19, 12)), (unsigned)bits(cid, 11, 8));
}
