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

#define CLOCKS_DEFAULT_SYS_MHZ  150u
#define CLOCKS_DEFAULT_WIFI_MHZ 40u     // the most the Wi-Fi bus runs at unless set: 37.5 at 150 MHz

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

// --- the system clock (docs/design/clocks.md §6, §7) ----------------------------------------------
//
// The setting (sos_config_t.sys_clock) is one byte: the clock's place in a fixed list, 0 being the
// default, and how far it has been proven. A new clock's first boot is a trial. The setting says
// `tried` before the switch, so that whatever ends that run, a power cut included, leaves it so,
// and the next boot stays at 150 MHz.

typedef enum {
    CLOCKS_NEW,                         // just set: the next boot is its trial
    CLOCKS_TRIED,                       // a trial began and hasn't passed
    CLOCKS_GOOD,                        // a trial passed
} clocks_proof_t;

#define CLOCKS_TRIAL_S 180u             // a run this long passes (as GLITCHDET_STABLE_S)

bool clocks_sys_ok(uint8_t stored);     // a value this firmware writes
uint8_t clocks_sys_store(unsigned mhz, clocks_proof_t proof);   // 0 for 150; CLOCKS_SYS_NONE: not
#define CLOCKS_SYS_NONE 0xffu                                   // on the list
unsigned clocks_sys_mhz(uint8_t stored);                        // 150 for 0
clocks_proof_t clocks_sys_proof(uint8_t stored);
// The PLL's setting for a clock on the list: the VCO's Hz and the two dividers after it.
bool clocks_sys_pll(unsigned mhz, uint32_t *vco_hz, unsigned *div1, unsigned *div2);

typedef struct {
    unsigned mhz;                       // what this boot runs at
    uint8_t store;                      // the setting from here on, saved before the switch
    bool trial;                         // this run is the clock's trial
    bool failed_now;                    // a clock that was good is given up: the last run crashed
} clocks_boot_t;

// What to do at boot: `marker_mhz` is what the last run left in the marker register (0: nothing; it
// is cleared once a run is stable, or by a reboot that was asked for), `crashed` whether that run
// ended in a watchdog timeout, a fault or a glitch detector reset.
clocks_boot_t clocks_boot_decide(uint8_t stored, unsigned marker_mhz, bool crashed);

// The Wi-Fi bus's PIO divider for at most `max_mhz`, at two PIO cycles a bit.
unsigned clocks_wifi_divider(unsigned sys_mhz, unsigned max_mhz);

// On the board (clocks_board.c), in this order from main():
void clocks_boot(void);                 // after settings_init(): switches, if the setting says so
void clocks_radio(bool started);        // after the Wi-Fi driver's start
void clocks_poll(void);                 // every pass: a stable run passes the trial
void clocks_reboot(void);               // before a reboot that was asked for
// The clock that didn't pass its trial, so that this run is at 150 MHz; 0: none.
unsigned clocks_failed_mhz(void);

struct shell;
void clocks_command(struct shell *sh, char *args);      // clocks_board.c

#endif
