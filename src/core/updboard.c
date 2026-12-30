// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updboard.h"

#include <stddef.h>
#include <string.h>

static const struct {
    const char *board;                  // the record's, up to and with its first '/'
    uint32_t limit;
    const char *plain, *card;
} boards[] = {
    {"pimoroni_pico_plus2_w_rp2350/", UPDBOARD_MOST, "a Pico Plus 2 W", "a Pico Plus 2 W with an Adalogger"},
    {"pico2_w/", 0x1f8000u, "a Pico 2 W", "a Pico 2 W with an Adalogger"},
};
#define NO_RECORD 0x3f6000u             // a flash of 4 MB below its ten stores (core/flashlayout.h)

static int find(const char *record) {
    for (int i = 0; i < (int)(sizeof(boards) / sizeof(boards[0])); i++)
        if (!strncmp(record, boards[i].board, strlen(boards[i].board)))
            return i;
    return -1;
}

uint32_t updboard_limit(const char *record) {
    if (!record)
        return NO_RECORD;
    int i = find(record);
    return i < 0 ? 0 : boards[i].limit;
}

const char *updboard_name(const char *record) {
    int i = record ? find(record) : -1;
    if (i < 0)
        return NULL;
    return strncmp(record + strlen(boards[i].board), "adalogger/", 10) ? boards[i].plain : boards[i].card;
}
