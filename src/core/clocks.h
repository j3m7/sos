// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's clocks in one table: `clocks` (docs/design/clocks.md). This half is the text and the
// arithmetic, tested on the host; clocks_board.c reads the hardware.

#ifndef CORE_CLOCKS_H
#define CORE_CLOCKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What each clock may run at, in kHz: the chips' own ratings.
#define CLOCKS_LIMIT_SYS_KHZ   150000u  // RP2350
#define CLOCKS_LIMIT_PSRAM_KHZ 109000u  // APS6404L-3SQR at 3.3 V (133 MHz is for 3.0 V)
#define CLOCKS_LIMIT_FLASH_KHZ 133000u  // Winbond W25Q
#define CLOCKS_LIMIT_SD_KHZ    25000u   // the SD standard, in SPI mode
#define CLOCKS_LIMIT_WIFI_KHZ  50000u   // CYW43439, gSPI

typedef struct {
    const char *name;                   // "sys"
    uint32_t khz;                       // what it runs at; 0: not running
    uint32_t limit_khz;                 // what it may run at; 0: none of its own
    const char *source;                 // the clock it is divided from, or where it comes from
    unsigned divider;                   // from `source`; 0: not a division
    uint32_t asked_khz;                 // what `clocks <name>` asked for; 0: can't be set
    const char *note;                   // said at the end of the line; NULL: nothing
} clocks_row_t;

#define CLOCKS_ASKED_DEFAULT UINT32_MAX // asked_khz: it can be set, and isn't
#define CLOCKS_LINE_MAX 96
#define CLOCKS_MHZ_MAX 20

// "36.3 MHz". Returns out.
const char *clocks_mhz(char *out, size_t cap, uint32_t khz);

// "37.5" as tenths of a MHz: 375. False if it isn't a number with at most one decimal, or is
// outside min to max (tenths).
bool clocks_parse(const char *s, unsigned min, unsigned max, unsigned *tenths);

// The table's heading, and a clock's line, without a newline. Returns out.
const char *clocks_heading(char *out, size_t cap);
const char *clocks_format(char *out, size_t cap, const clocks_row_t *row);

// A clock divided from another, in kHz, rounded to the nearest; 0 if the divider is 0.
uint32_t clocks_divided(uint32_t source_khz, unsigned divider);

// The divider the SPI block uses for at most `want_khz`: the smallest even one that doesn't pass it
// (spi_set_baudrate()). 0 if either is 0.
unsigned clocks_spi_divider(uint32_t source_khz, uint32_t want_khz);

// Over its limit by more than measuring it can explain (0.1 %).
bool clocks_over(const clocks_row_t *row);

struct shell;
void clocks_command(struct shell *sh, char *args);      // clocks_board.c

#endif
