// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_KEYSECTOR_H
#define SOS_KEYSECTOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The last 4 KB flash sector holds the device's keys, one flash page (256 bytes) each, well
// clear of the firmware image and of the configuration sectors below it. `picotool load`,
// `config reset` and provisioning don't touch it, so the keys survive reflashing.
enum {
    KEYSECTOR_HOSTKEY,      // the SSH host key (ssh/hostkey.c)
    // Retired: older firmware kept the SD cards' device key here, in the clear (#409). It is
    // never copied forward (keysector_write leaves it erased), and keysector_scrub_retired()
    // zeroes what is left of it at boot.
    KEYSECTOR_RETIRED,
    KEYSECTOR_PAGES
};

// What a page holds: erased (all 0xff), zeroed (all 0x00: wiped in place), or data.
typedef enum { KEYSECTOR_PAGE_ERASED, KEYSECTOR_PAGE_ZEROED, KEYSECTOR_PAGE_DATA } keysector_state_t;

static inline keysector_state_t keysector_page_state(const uint8_t *page, size_t len) {
    bool ones = true, zeros = true;
    for (size_t i = 0; i < len; i++) {
        ones = ones && page[i] == 0xff;
        zeros = zeros && page[i] == 0;
    }
    return ones ? KEYSECTOR_PAGE_ERASED : zeros ? KEYSECTOR_PAGE_ZEROED : KEYSECTOR_PAGE_DATA;
}

// The page as stored (read through the XIP window).
const uint8_t *keysector_page(unsigned page);

// Replace one page (FLASH_PAGE_SIZE bytes; NULL erases it), keeping the others. The sector is
// erased and rewritten, so a power cut during the write can lose every key in it: called only
// when a key is created or erased.
// The retired page always comes out erased, whatever it held.
bool keysector_write(unsigned page, const uint8_t *data);

// At boot: if the retired page still holds data (an old firmware's SD device key, in the clear),
// program it to zeros in place. Flash programming can only clear bits, so this needs no erase:
// the host key's page is never touched, and a power cut can't lose it. True if the page holds no
// data afterwards (or already held none).
bool keysector_scrub_retired(void);

// The retired page's state as stored (for `health state-dump`).
keysector_state_t keysector_retired_state(void);

// --- the SSH host key's second copy (#410) -------------------------------------------------------
// Page 0 of its own sector (core/flashlayout.h, -7), so that a power cut while one copy's sector
// is rewritten leaves the other whole. ssh/hostkey.c writes this copy first and the key sector's
// page after it, and repairs whichever copy differs from the one in use.

const uint8_t *keysector_copy_page(void);

// Replace the copy (FLASH_PAGE_SIZE bytes; NULL erases it): the sector is erased and the page
// programmed from RAM. True if it reads back as written.
bool keysector_copy_write(const uint8_t *data);

#endif
