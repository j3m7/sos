// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How often programs and libraries were started since the boot, and when each was last used (#2203): for `progmem -v`.
//
// A line for each by the key of its code in the list of shared code (core/parts.h), not by its copy in flash: so starts before there is
// a copy count too, and stay when a copy makes room. A new version of a file is another line. There are CODEUSE_LINES and no more: for
// another one the line goes that was used longest ago and isn't now.
//
// Pure C, host tested (tests/test_codeuse.c). Core 0's main loop only, as the list of shared code, whichever core the programs run on.

#ifndef SOS_CODEUSE_H
#define SOS_CODEUSE_H

#include <stdbool.h>
#include <stdint.h>

#define CODEUSE_LINES   64u                 // more than can run at once (PARTS_USERS)
#define CODEUSE_KEY     8u                  // of the key's bytes
#define CODEUSE_NAME    29u

typedef struct {
    uint8_t key[CODEUSE_KEY];
    uint32_t starts, flash;                 // and how many of these ran from flash; starts 0: a free line
    uint32_t stamp;                         // the higher, the later it was started or ended
    uint32_t last_s;                        // the uptime then
    uint32_t bytes;                         // of its code
    uint16_t running;
    char name[CODEUSE_NAME + 1];            // the file's, without its directories; a longer one is cut
} codeuse_line_t;

// Zero: nothing was started.
typedef struct {
    codeuse_line_t line[CODEUSE_LINES];
    uint32_t stamp;
    bool lost;                              // a line had to go: what has none may have been started
} codeuse_t;

void codeuse_start(codeuse_t *u, const uint8_t *key, const char *path, uint32_t bytes, bool from_flash, uint32_t now_s);
// Once for each start. One whose line isn't there is let be.
void codeuse_end(codeuse_t *u, const uint8_t *key, uint32_t now_s);
// NULL: it has none.
const codeuse_line_t *codeuse_find(const codeuse_t *u, const uint8_t *key);
// The lines' numbers, what runs first and then by the last use, the latest first. How many.
unsigned codeuse_order(const codeuse_t *u, uint8_t order[CODEUSE_LINES]);

#endif
