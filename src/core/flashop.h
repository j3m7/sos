// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FLASHOP_H
#define SOS_FLASHOP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Erasing or programming the flash the firmware runs from. The SDK's flash_safe_execute() stops
// the other core and turns interrupts off for as long as `fn` runs, so for that long nothing
// else is served: not the Wi-Fi driver, not USB. An erase takes tens of milliseconds. It is the
// longest time this firmware spends with interrupts off (issue #109), so every such write goes
// through here and is timed. `uptime` shows the figures.
//
// Main loop only. Returns true if `fn` ran.
//
// `store` says whose data it is: while an installed image is on trial (docs/design/ota.md §6) the
// stores that the older image must find as it left them are held, and a write to one is refused.
typedef enum {
    FLASHOP_CONFIG,
    FLASHOP_FEATURES,
    FLASHOP_HOSTKEY,
    FLASHOP_ROOT,           // the root secret
    FLASHOP_FAILCOUNT,      // wrong console passwords
    FLASHOP_HISTORY,
    FLASHOP_UPDATE,         // the update slots, and what is kept beside them
    FLASHOP_SHRED,          // `shred`: its record, and all the others erased
    FLASHOP_CODE,           // the copies of programs' code (core/codeflash.h)
} flashop_store_t;
bool flashop_run(flashop_store_t store, void (*fn)(void *), void *param);

static inline bool flashop_store_held(flashop_store_t store) {
    return store == FLASHOP_CONFIG || store == FLASHOP_FEATURES || store == FLASHOP_HOSTKEY ||
           store == FLASHOP_ROOT;
}

// On trial: set before the first store is read at boot, cleared once the image is confirmed.
void flashop_hold(bool on);
bool flashop_holding(void);
// What a command says that was refused for it.
#define FLASHOP_HELD_TEXT "new firmware is on trial: run 'update keep' first"

typedef struct {
    uint32_t count;         // writes since boot
    uint32_t last_us;       // how long the last one held interrupts off
    uint32_t max_us;        // the longest
} flashop_stats_t;

flashop_stats_t flashop_stats(void);

#ifdef SOS_TEST_COMMANDS
// `psram test` (M3, docs/design/psram.md §8): the writes since flashop_probe_reset(), so one
// action made of several erases and programs (a configuration save) is timed as a whole: how many
// ran, their interrupts-off time added up, and the longest.
typedef struct {
    uint32_t ops;
    uint64_t sum_us;
    uint32_t max_us;
} flashop_probe_t;
void flashop_probe_reset(void);
flashop_probe_t flashop_probe(void);
// Called by flashop_run() just before each operation's lockout (NULL: none), so M3 can set the
// cache's state for every operation of a multi-operation action, not only the first.
void flashop_set_pre_hook(void (*fn)(void));
#endif

// Is [src, src + len) inside [lo, hi)? Programming flash reads its source while the flash can't
// be read, so the source must be in RAM: a buffer in flash (a const array, say) locks the chip up
// mid-write, at every boot if the write runs at boot (#421's first board run). flashop.c wraps
// flash_range_program() (-Wl,--wrap) with this check against SRAM_BASE/SRAM_END, for every
// caller: a bad source is refused, the write doesn't happen, and flashop_run() returns false and
// says why, instead of the board locking up.
static inline bool flashop_source_in_ram(uintptr_t src, size_t len, uintptr_t lo, uintptr_t hi) {
    return src >= lo && src <= hi && len <= hi - src;
}

#endif
