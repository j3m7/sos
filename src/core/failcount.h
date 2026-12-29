// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A count of wrong console passwords that survives a reboot (issue #64).
//
// The console delays the next password check after each wrong one (shell/login.h). Kept only in
// RAM, that count starts again at every boot, so pulling the power between guesses would skip
// the delays. Here it is kept in flash: the count of password checks STARTED since the last
// right password. It is recorded before a check begins, and cleared after a right one. So a
// check that was cut short by a reset counts as a wrong one, which is what makes cutting the
// power useless.
//
// What it is and isn't. It slows down guessing at the console for someone who doesn't rewrite
// the flash. While the USB bootloader is enabled, someone with a cable can erase this sector
// and start from zero; the slow password derivation is then the only limit, as it was before.
//
// How it is stored: one flash sector, written so that counting needs no erase. Flash bits can
// be cleared one at a time without erasing; an erase sets a whole sector's bits again and
// wears it.
//
//   bytes 0..7      a marker, so that whatever the sector held before isn't read as a count
//   attempts track  one bit cleared for each check started
//   cleared track   bits cleared up to the attempts count at the last right password
//
// The count is the first minus the second. The sector is erased only when the attempts track
// is full, which takes thousands of checks.
//
// The last page holds a second count, of the wrong answers to `sudo` (docs/design/sudo.md §6), in
// two tracks of its own, so that someone guessing over SSH never makes the console wait. Whichever
// count needs the sector erased, both are written back. Firmware from before `sudo` leaves that
// page alone until it erases the sector.
//
// This file has no hardware in it and is unit tested on the host; core/failflash.c puts it on
// the board's flash.

#ifndef SOS_FAILCOUNT_H
#define SOS_FAILCOUNT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FAILCOUNT_SECTOR 4096
#define FAILCOUNT_PAGE   256
// The two tracks: 7 pages each, after the marker's page. 14336 checks before an erase.
#define FAILCOUNT_TRACK_BYTES (7 * FAILCOUNT_PAGE)
#define FAILCOUNT_CAPACITY    (FAILCOUNT_TRACK_BYTES * 8u)
// The two tracks of `sudo`'s count: half a page each. 1024 checks before an erase.
#define FAILCOUNT_SUDO_TRACK_BYTES (FAILCOUNT_PAGE / 2)
#define FAILCOUNT_SUDO_CAPACITY    (FAILCOUNT_SUDO_TRACK_BYTES * 8u)
// When an attempts track is full the sector is erased and the outstanding count written
// back, capped at this: more than enough for the longest delay.
#define FAILCOUNT_CARRY_MAX 64u

// The wait after the nth wrong answer in a row: 1 s, 2 s, 4 s ... up to 30 s (shell/login.c,
// core/keymode.c). As the count is kept across reboots, a reset doesn't shorten it. Whoever can
// rewrite the flash can still reset the count; every check costs its slow derivation regardless.
static inline uint32_t failcount_delay_ms(unsigned n) {
    if (n == 0)
        return 0;
    return n > 5 ? 30000 : 1000u << (n - 1);
}

typedef struct {
    void *ctx;
    // The sector as it is now, FAILCOUNT_SECTOR bytes. NULL: there is no sector to use (it
    // counts as holding nothing, and the count is then kept in RAM only).
    const uint8_t *(*read)(void *ctx);
    // Program one page (FAILCOUNT_PAGE bytes): bits can go from 1 to 0 only.
    bool (*program)(void *ctx, unsigned page, const uint8_t *data);
    // Erase the sector: every bit 1.
    bool (*erase)(void *ctx);
} failcount_store_t;

// Read the sector. From here on the count is kept in RAM as well and the functions below keep
// the two in step. A sector without the marker counts as zero.
void failcount_init(const failcount_store_t *store);

// Checks started since the last right password.
unsigned failcount_get(void);

// A check is about to start: count it, in flash first. Every write is read back. Returns false
// if it couldn't be written or didn't take (the count in RAM goes up all the same, and never
// down, so the delays still grow until the next reboot).
bool failcount_attempt(void);

// The password was right: the count is zero again. False if that couldn't be written.
bool failcount_clear(void);

// The same three for `sudo`'s count. A check may start only if failcount_sudo_attempt() is true.
unsigned failcount_sudo_get(void);
bool failcount_sudo_attempt(void);
bool failcount_sudo_clear(void);

// What a sector holds, for the `failcount` health check and `health state-dump`. Reads only.
typedef enum {
    FAILCOUNT_SECTOR_NONE,      // no sector to read (sector NULL)
    FAILCOUNT_SECTOR_ERASED,    // every byte 0xff: nothing counted since it was erased
    FAILCOUNT_SECTOR_MARKED,    // the marker: the tracks are counts
    FAILCOUNT_SECTOR_OTHER,     // neither: read as 0, and the next check writes a fresh sector
} failcount_sector_t;

typedef struct {
    failcount_sector_t state;
    unsigned attempts, cleared; // each track's count, as failcount_init() reads them (MARKED)
    bool stray;                 // a track has cleared bits after its count
    bool cleared_over;          // the cleared track is longer than the attempts track
    unsigned sudo_attempts, sudo_cleared;   // `sudo`'s tracks
    bool sudo_bad;              // either of the two faults above, in them
} failcount_info_t;

void failcount_inspect(const uint8_t *sector, failcount_info_t *out);

#endif
