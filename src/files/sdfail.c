// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See sdfail.h.

#include "files/sdfail.h"

#include <stdio.h>

void sdfail_note(sdfail_t *first, const sdfail_t *now) {
    if (first->in_a_row && !first->over) {
        first->in_a_row++;
        return;
    }
    *first = *now;
    first->in_a_row = 1;
    first->over = false;
}

void sdfail_worked(sdfail_t *first, sdfail_op_t op) {
    if (op != SDFAIL_READ || first->op == SDFAIL_READ)
        first->over = true;
}

// The codes are bits (sd_card_constants.h, which the host tests build this file without; sdcard.c
// asserts that they are these), and a card's status can set several: the one that says most first.
const char *sdfail_words(int code) {
    static const struct { int bit; const char *words; } codes[] = {
        { 1 << 4, "there is no card" },
        { 1 << 7, "the card didn't answer" },
        { 1 << 3, "the card isn't started" },
        { 1 << 5, "the card is write protected" },
        { 1 << 15, "the card can't read the data" },
        { 1 << 8, "the data was damaged on the way (CRC)" },
        { 1 << 10, "the card failed the write" },
        { 1 << 12, "the card is still busy erasing" },
        { 1 << 11, "the erase took too long" },
        { 1 << 9, "the card failed the erase" },
        { 1 << 2, "the address, or the card's state, was refused" },
        { 1 << 1, "the card doesn't know the command" },
    };
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
        if (code & codes[i].bit)
            return codes[i].words;
    return "an error";
}

void sdfail_what(const sdfail_t *f, char *out, size_t cap) {
    static const char *const doing[] = {
        [SDFAIL_READ] = "reading", [SDFAIL_WRITE] = "writing", [SDFAIL_ERASE] = "erasing",
    };
    if (f->op == SDFAIL_SYNC)
        snprintf(out, cap, "ending a write: %s (%d)", sdfail_words(f->code), f->code);
    else
        snprintf(out, cap, "%s %lu sector%s at %lu: %s (%d)", doing[f->op],
                 (unsigned long)f->count, f->count == 1 ? "" : "s", (unsigned long)f->sector,
                 sdfail_words(f->code), f->code);
}

#define MHZ_FMT "%lu.%lu MHz"
#define MHZ(khz) (unsigned long)((khz) / 1000), (unsigned long)((khz) % 1000 / 100)
#define MB(sectors) (unsigned long long)((sectors) / 2048)

void sdfail_when(const sdfail_t *f, uint64_t now_us, char *out, size_t cap) {
    char row[40] = "", ago[24];
    if (f->in_a_row > 1)
        snprintf(row, sizeof(row), "the first of %lu failures, ", (unsigned long)f->in_a_row);
    uint32_t s = now_us > f->at_us ? (uint32_t)((now_us - f->at_us) / 1000000) : 0;
    if (s < 120)
        snprintf(ago, sizeof(ago), "%lu s", (unsigned long)s);
    else if (s < 7200)
        snprintf(ago, sizeof(ago), "%lu min", (unsigned long)(s / 60));
    else
        snprintf(ago, sizeof(ago), "%lu h", (unsigned long)(s / 3600));
    snprintf(out, cap, "%s%s ago (uptime %lu s)%s%s, at " MHZ_FMT ", %llu MB written since the card "
             "was started", row, ago, (unsigned long)(f->at_us / 1000000), f->who ? ", in " : "",
             f->who ? f->who : "", MHZ(f->khz), MB(f->written));
}

void sdfail_ended(const sdfail_t *f, char *out, size_t cap) {
    char where[24] = "";
    if (f->op != SDFAIL_SYNC)
        snprintf(where, sizeof(where), " at sector %lu", (unsigned long)f->sector);
    snprintf(out, cap, "%s%s, %llu MB written, at " MHZ_FMT, sdfail_words(f->code), where,
             MB(f->written), MHZ(f->khz));
}

bool sdfail_write_said(sdfail_writes_t *w, uint32_t sector, uint32_t count) {
    if (w->said < SDFAIL_WRITES_SAID) {
        w->said++;
        return true;
    }
    uint32_t last = sector + (count ? count - 1 : 0);
    if (!w->held || sector < w->from)
        w->from = sector;
    if (!w->held || last > w->to)
        w->to = last;
    w->held++;
    return false;
}
