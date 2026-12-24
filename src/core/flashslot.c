// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/flashslot.h"

#include <string.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include "core/flashlayout.h"
#include "core/flashop.h"

typedef struct {
    uint32_t offset;
    const uint8_t *data;        // whole pages, programmed from where they are (in RAM)
    size_t whole;               // their length: a multiple of FLASH_PAGE_SIZE
    const uint8_t *tail;        // then one more page (the rest, padded), or NULL
} write_job_t;

static void do_write(void *param) {
    const write_job_t *job = param;
    flash_range_erase(job->offset, FLASH_SECTOR_SIZE);
    if (job->whole)
        flash_range_program(job->offset, job->data, job->whole);
    if (job->tail)
        flash_range_program(job->offset + (uint32_t)job->whole, job->tail, FLASH_PAGE_SIZE);
}

// Programming works in whole pages. The record's whole pages are programmed straight from the
// caller's buffer and only its last, partial page is copied (and padded with 0xff, which
// leaves flash as erased), so this needs a page of stack and not a sector-sized buffer.
bool flashslot_write(flashop_store_t store, uint32_t offset, const void *data, size_t len) {
    uint8_t tail[FLASH_PAGE_SIZE];
    if (len > FLASH_SECTOR_SIZE)
        return false;
    size_t whole = len / FLASH_PAGE_SIZE * FLASH_PAGE_SIZE, rest = len - whole;
    // Flash can't be read while it is being programmed: whole pages must come from RAM. (What
    // is shorter than a page, like the header that blanks a slot, is copied below wherever it
    // is.)
    if (whole && flashlayout_in_flash((uintptr_t)data))
        return false;
    if (rest) {
        memset(tail, 0xff, sizeof(tail));
        memcpy(tail, (const uint8_t *)data + whole, rest);
    }
    // Interrupts (Wi-Fi, USB) pause while the sector is erased and programmed: tens of ms
    // (core/flashop.h times it).
    write_job_t job = { offset, data, whole, rest ? tail : NULL };
    return flashop_run(store, do_write, &job);
}
