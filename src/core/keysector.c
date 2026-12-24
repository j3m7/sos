// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/keysector.h"

#include <string.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include "core/flashlayout.h"
#include "core/flashop.h"
#include "core/log.h"

#define KEYSECTOR_OFFSET FLASHLAYOUT_KEYS_OFFSET     // the last sector (core/flashlayout.h)

_Static_assert(KEYSECTOR_PAGES * FLASH_PAGE_SIZE <= FLASH_SECTOR_SIZE, "pages fit the sector");

static uint8_t pages[KEYSECTOR_PAGES * FLASH_PAGE_SIZE];

extern char __flash_binary_end;         // the image's end (the linker's): it must stay below

const uint8_t *keysector_page(unsigned page) {
    return flashlayout_ptr(KEYSECTOR_OFFSET + page * FLASH_PAGE_SIZE);
}

static void do_write(void *param) {
    (void)param;
    flash_range_erase(KEYSECTOR_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(KEYSECTOR_OFFSET, pages, sizeof(pages));
}

bool keysector_write(unsigned page, const uint8_t *data) {
    if (page >= KEYSECTOR_PAGES)
        return false;
    if ((uintptr_t)&__flash_binary_end > XIP_BASE + KEYSECTOR_OFFSET) {
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "keys: firmware image overlaps the key sector");
        return false;
    }
    memcpy(pages, keysector_page(0), sizeof(pages));
    // Never carried forward (#409): an old firmware's device key may be in it.
    memset(pages + KEYSECTOR_RETIRED * FLASH_PAGE_SIZE, 0xff, FLASH_PAGE_SIZE);
    if (data)
        memcpy(pages + page * FLASH_PAGE_SIZE, data, FLASH_PAGE_SIZE);
    else
        memset(pages + page * FLASH_PAGE_SIZE, 0xff, FLASH_PAGE_SIZE);
    bool ok = flashop_run(FLASHOP_HOSTKEY, do_write, NULL) &&
              !memcmp(keysector_page(0), pages, sizeof(pages));
    memset(pages, 0, sizeof(pages));        // keys don't stay in RAM
    return ok;
}

keysector_state_t keysector_retired_state(void) {
    return keysector_page_state(keysector_page(KEYSECTOR_RETIRED), FLASH_PAGE_SIZE);
}

// What is programmed over the retired page. In RAM, NOT const: a const array lives in flash, and
// flash can't be read while it is being programmed (the source of flash_range_program must be
// RAM: the board locked up when it wasn't, #421's first board run).
static uint8_t zeros[FLASH_PAGE_SIZE];

static void do_zero(void *param) {
    (void)param;
    flash_range_program(KEYSECTOR_OFFSET + KEYSECTOR_RETIRED * FLASH_PAGE_SIZE, zeros,
                        sizeof(zeros));
}

bool keysector_scrub_retired(void) {
    if (keysector_retired_state() != KEYSECTOR_PAGE_DATA || flashop_holding())   // later, then
        return true;
    if ((uintptr_t)&__flash_binary_end > XIP_BASE + KEYSECTOR_OFFSET)
        return false;                   // the image reaches the key sector: no store here
    bool ok = flashop_run(FLASHOP_HOSTKEY, do_zero, NULL) && keysector_retired_state() == KEYSECTOR_PAGE_ZEROED;
    if (ok)
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                "keys: wiped an old firmware's SD device key left in the key sector (#409)");
    else
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "keys: an old firmware's SD device key is still in the key sector "
                "(wiping it failed)");
    return ok;
}

// --- the host key's second copy (#410) ----------------------------------------------------------

#define COPY_OFFSET FLASHLAYOUT_HOSTKEY_COPY_OFFSET

// What is programmed: in RAM (the source of flash_range_program must be, core/flashop.h).
static uint8_t copy_page[FLASH_PAGE_SIZE];

const uint8_t *keysector_copy_page(void) {
    return flashlayout_ptr(COPY_OFFSET);
}

static bool copy_erase_only;             // keysector_copy_write(NULL): erase, program nothing

static void do_copy_write(void *param) {
    (void)param;
    flash_range_erase(COPY_OFFSET, FLASH_SECTOR_SIZE);
    if (!copy_erase_only)
        flash_range_program(COPY_OFFSET, copy_page, sizeof(copy_page));
}

bool keysector_copy_write(const uint8_t *data) {
    if ((uintptr_t)&__flash_binary_end > XIP_BASE + COPY_OFFSET) {
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR,
                "keys: firmware image overlaps the host key's second copy");
        return false;
    }
    copy_erase_only = data == NULL;
    if (data)
        memcpy(copy_page, data, sizeof(copy_page));
    else
        memset(copy_page, 0xff, sizeof(copy_page));
    bool ok = flashop_run(FLASHOP_HOSTKEY, do_copy_write, NULL) &&
              !memcmp(keysector_copy_page(), copy_page, sizeof(copy_page));
    memset(copy_page, 0, sizeof(copy_page));      // keys don't stay in RAM
    return ok;
}
