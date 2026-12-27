// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See sdcard_shred.h.

#include "files/sdcard_shred.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/random.h"
#include "core/wdog.h"
#include "files/card_erase.h"
#include "files/sdcard.h"
#include "files/sdcrypt.h"

#define SECTOR   512u
#define BLOCK    32u                    // sectors a write
#define GIVE_UP  8u                     // failed writes in a row
#define START_TRIES 30u                 // a second apart

static bool headers(uint8_t *buf) {
    memset(buf, 0, SECTOR);
    bool a = sdcard_hold_write_raw(0, 1, buf), b = sdcard_hold_write_raw(SDCRYPT_BACKUP, 1, buf);
    return sdcard_hold_sync() && a && b;
}

bool sdcard_shred_headers(void) {
    char why[80];
    uint64_t sectors;
    static uint8_t buf[SECTOR] __attribute__((aligned(4)));
    sdcard_health_t st;
    sdcard_health_state(&st);
    if (!sdcard_shred_take() || !(st.encrypted || st.locked))
        return false;
    if (!sdcard_hold_begin(SDCARD_HOLD_RAW, "shred", NULL, &sectors, why, sizeof(why)))
        return false;
    bool ok = headers(buf);
    sdcard_hold_end();
    return ok;
}

static bool overwrite(uint8_t *buf, uint64_t sectors, void (*say)(const char *)) {
    unsigned failed = 0, in_a_row = 0, told = 0;
    for (uint64_t at = 0; at < sectors && in_a_row < GIVE_UP; at += BLOCK) {
        uint32_t n = sectors - at < BLOCK ? (uint32_t)(sectors - at) : BLOCK;
        wdog_feed();
        if (random_bytes(NULL, buf, n * SECTOR) && sdcard_hold_write_raw(at, n, buf)) {
            in_a_row = 0;
        } else {
            failed++;
            in_a_row++;
        }
        unsigned percent = (unsigned)(at * 100 / sectors);
        if (percent != told) {
            char line[12];
            told = percent;
            snprintf(line, sizeof(line), "%u%% ", percent);
            say(line);
        }
    }
    return sdcard_hold_sync() && !failed;
}

static card_erased_t erase(void *ctx, uint64_t first, uint32_t count) {
    (void)ctx;
    sdcard_erase_t r = sdcard_hold_erase_raw(first, count);
    return r == SDCARD_ERASE_OK      ? CARD_ERASED
           : r == SDCARD_ERASE_ABORT ? CARD_ERASE_LATE
                                     : CARD_ERASE_FAILED;
}
static bool read_one(void *ctx, uint64_t sector, uint8_t *buf) {
    (void)ctx;
    return sdcard_hold_read_raw(sector, 1, buf);
}
static void beat(void *ctx, uint64_t done) {
    (void)ctx;
    (void)done;
    wdog_feed();
}
static const card_erase_io_t card_io = {.erase = erase, .read = read_one, .beat = beat};

shred_card_t sdcard_shred(bool full, void (*say)(const char *text)) {
    char why[80];
    uint64_t sectors;
    // The restart didn't take the card's power: it may still be at what it was doing before.
    bool up = false;
    for (unsigned n = 0; n < START_TRIES && !up; n++) {
        if (n)
            sleep_ms(1000);
        wdog_feed();
        up = sdcard_hold_begin(SDCARD_HOLD_RAW, "shred", NULL, &sectors, why, sizeof(why));
    }
    if (!up)
        return strcmp(why, "no card") ? SHRED_CARD_FAILED : SHRED_CARD_NONE;
    uint8_t *buf = heap_alloc(HEAP_FILES, BLOCK * SECTOR);
    if (!buf) {
        sdcard_hold_end();
        return SHRED_CARD_FAILED;
    }
    bool ok = headers(buf);             // first: on an encrypted card nothing opens after this
    bool over = full && overwrite(buf, sectors, say);
    sdcard_erase_info_t info;
    bool erased = sdcard_hold_erase_info(&info) && info.has_erase &&
                  card_erase_all(&card_io, sectors, info.au_sectors) == CARD_ERASED;
    uint64_t where;
    ok = headers(buf) && ok;
    shred_card_t r = !ok ? SHRED_CARD_FAILED : over ? SHRED_CARD_DONE
                   : full || !erased ? SHRED_CARD_FAILED
                   : card_erase_check(&card_io, sectors, SDCRYPT_BACKUP, buf, &where) == CARD_EMPTY
                       ? SHRED_CARD_DONE : SHRED_CARD_LEFT;
    heap_release(HEAP_FILES, buf);
    sdcard_hold_end();
    return r;
}
