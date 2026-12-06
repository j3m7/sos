// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: the 16 MB QSPI flash.
//
//   1. the JEDEC id (9Fh), the size from SFDP (5Ah), the flash's own unique id (4Bh);
//   2. erase the test area, check it reads 0xFF;
//   3. a marker at the start of every 1 MB of it: a part smaller than 16 MB that ignores the top
//      address bits shows a later marker where an earlier one should be (programming can only
//      clear bits, so an overwritten marker never reads back right);
//   4. program the test area with a pattern that depends on each word's address and the pass,
//      then read it back three ways: the uncached XIP window, the cached one, and direct reads
//      (03h through flash_do_cmd) of 256 bytes in every 64 KB;
//   5. erase the test area again.
//
// The test area: in hwcheck (RAM only) all 16 MB, so the flash is left erased and the board
// starts in BOOTSEL until something is loaded. In hwcheck_park, which lives in the first 1 MB of
// the flash, 1 MB to 16 MB, and only on a pass that asks for it ('f'): its own image is hashed
// before and after, and stays, so the board still starts it.
//
// Rates are printed for the erase, the program and the reads. In hwcheck, XIP is the boot ROM's
// plain serial mode (flash_start_xip() in hwcheck.c), so the read rates aren't a flash boot's.

#include "hwcheck.h"

#include <string.h>

#include "hardware/flash.h"
#include "hardware/xip_cache.h"
#include "pico/stdlib.h"

#define MB (1024u * 1024u)
#define FLASH_BYTES (16u * MB)
#define LO (HWCHECK_PARK ? MB : 0u)        // the test area's start (above the park image)
#define CACHED ((const volatile uint32_t *)XIP_BASE)
#define UNCACHED ((const volatile uint32_t *)XIP_NOCACHE_NOALLOC_BASE)

static uint8_t buf[FLASH_SECTOR_SIZE] __attribute__((aligned(4)));

// Direct read: 03h, a 24-bit address, then n bytes (at most 256).
static void spi_read(uint32_t addr, uint8_t *out, size_t n) {
    static uint8_t tx[4 + 256], rx[4 + 256];
    memset(tx, 0, 4 + n);
    tx[0] = 0x03;
    tx[1] = (uint8_t)(addr >> 16);
    tx[2] = (uint8_t)(addr >> 8);
    tx[3] = (uint8_t)addr;
    HW_QUIET(flash_do_cmd(tx, rx, 4 + n));
    memcpy(out, rx + 4, n);
}

// SFDP: the header at 0 points to the basic parameter table, whose second word is the density
// in bits (JESD216).
static uint32_t sfdp_bytes(void) {
    uint8_t tx[5 + 16] = {0x5a, 0, 0, 0, 0}, rx[5 + 16];
    HW_QUIET(flash_do_cmd(tx, rx, sizeof tx));
    const uint8_t *h = rx + 5;
    if (memcmp(h, "SFDP", 4))
        return 0;
    uint32_t table = h[12] | (uint32_t)h[13] << 8 | (uint32_t)h[14] << 16;
    uint8_t tx2[5 + 8] = {0x5a, (uint8_t)(table >> 16), (uint8_t)(table >> 8), (uint8_t)table, 0};
    uint8_t rx2[5 + 8];
    HW_QUIET(flash_do_cmd(tx2, rx2, sizeof tx2));
    uint32_t density = rx2[9] | (uint32_t)rx2[10] << 8 | (uint32_t)rx2[11] << 16 |
                       (uint32_t)rx2[12] << 24;
    if (density & 0x80000000u)
        return (density & 0x7fffffffu) >= 35 ? 0 : (uint32_t)(1ull << (density & 0x7fffffffu)) / 8;
    return (density + 1) / 8;
}

static void ids(void) {
    uint8_t tx[4] = {0x9f, 0, 0, 0}, rx[4];
    HW_QUIET(flash_do_cmd(tx, rx, sizeof tx));
    uint32_t jedec_bytes = rx[3] >= 10 && rx[3] < 32 ? 1u << rx[3] : 0;
    hw_result(jedec_bytes == FLASH_BYTES, "flash jedec id",
              "manufacturer 0x%02x, type 0x%02x, capacity 0x%02x (%lu KB; %lu KB expected)", rx[1],
              rx[2], rx[3], (unsigned long)(jedec_bytes / 1024), (unsigned long)(FLASH_BYTES / 1024));
    uint32_t sfdp = sfdp_bytes();
    hw_result(sfdp == FLASH_BYTES, "flash sfdp size", "%lu KB", (unsigned long)(sfdp / 1024));
    uint8_t uid[FLASH_UNIQUE_ID_SIZE_BYTES];
    HW_QUIET(flash_get_unique_id(uid));
    hw_info("flash unique id %02x%02x%02x%02x%02x%02x%02x%02x", uid[0], uid[1], uid[2], uid[3],
            uid[4], uid[5], uid[6], uid[7]);
}

// Erase the test area, 1 MB at a time; the time in microseconds.
static uint64_t erase_all(void) {
    uint64_t t = time_us_64();
    for (uint32_t off = LO; off < FLASH_BYTES; off += MB)
        HW_QUIET(flash_range_erase(off, MB));
    return time_us_64() - t;
}

// The first word of the test area that isn't 0xFFFFFFFF, or FLASH_BYTES / 4.
static size_t first_unerased(void) {
    for (size_t i = LO / 4; i < FLASH_BYTES / 4; i++)
        if (UNCACHED[i] != 0xffffffffu)
            return i;
    return FLASH_BYTES / 4;
}

static uint32_t pattern(uint32_t word, uint32_t seed) {
    return hw_mix(word ^ seed);
}

static bool markers(uint32_t seed) {
    for (uint32_t k = LO / MB; k < FLASH_BYTES / MB; k++) {
        uint32_t *w = (uint32_t *)buf;
        for (uint i = 0; i < FLASH_PAGE_SIZE / 4; i++)
            w[i] = hw_mix(k ^ seed ^ 0x6d61726bu);
        HW_QUIET(flash_range_program(k * MB, buf, FLASH_PAGE_SIZE));
    }
    bool ok = true;
    for (uint32_t k = LO / MB; k < FLASH_BYTES / MB; k++) {
        uint32_t got = UNCACHED[k * MB / 4], want = hw_mix(k ^ seed ^ 0x6d61726bu);
        if (got != want) {
            hw_info("marker at %lu MB reads 0x%08lx, wrote 0x%08lx", (unsigned long)k,
                    (unsigned long)got, (unsigned long)want);
            ok = false;
        }
    }
    // Erase the marker sectors again for the pattern.
    for (uint32_t k = LO / MB; k < FLASH_BYTES / MB; k++)
        HW_QUIET(flash_range_erase(k * MB, FLASH_SECTOR_SIZE));
    return ok;
}

#if HWCHECK_PARK
// A hash of the flash below the test area: the park image, which must stay as it was.
static uint32_t image_hash(void) {
    uint32_t h = 0x811c9dc5u;
    for (size_t i = 0; i < LO / 4; i++)
        h = hw_mix(h ^ UNCACHED[i]);
    return h;
}
#endif

void hw_flash_checks(uint pass, bool write) {
    uint32_t seed = hw_mix(0x85ebca6bu * pass + 1);
    const uint32_t area = FLASH_BYTES - LO;
    ids();
    if (!write) {
        hw_info("flash write test not run: this image keeps the flash as it is unless a pass "
                "asks ('f')");
        return;
    }
#if HWCHECK_PARK
    extern char __flash_binary_end;
    uint32_t image_bytes = (uint32_t)((uintptr_t)&__flash_binary_end - XIP_BASE);
    if (image_bytes > LO) {
        hw_result(false, "flash write test", "the image is %lu KB, over the %lu KB kept for it",
                  (unsigned long)(image_bytes / 1024), (unsigned long)(LO / 1024));
        return;
    }
    uint32_t before = image_hash();
#endif

    uint64_t erase_us = erase_all();
    size_t bad = first_unerased();
    hw_result(bad == FLASH_BYTES / 4, "flash erase", "%lu KB from %lu KB erased in %.1f s, "
              "all 0xff", (unsigned long)(area / 1024), (unsigned long)(LO / 1024),
              (double)erase_us / 1e6);
    if (bad != FLASH_BYTES / 4)
        hw_info("first word not erased at 0x%06lx", (unsigned long)(bad * 4));

    hw_result(markers(seed), "flash 1 MB markers", "%lu markers, each read back at its own MB "
              "(no aliasing)", (unsigned long)(area / MB));

    uint64_t t = time_us_64();
    for (uint32_t off = LO; off < FLASH_BYTES; off += FLASH_SECTOR_SIZE) {
        uint32_t *w = (uint32_t *)buf;
        for (uint i = 0; i < FLASH_SECTOR_SIZE / 4; i++)
            w[i] = pattern(off / 4 + i, seed);
        HW_QUIET(flash_range_program(off, buf, FLASH_SECTOR_SIZE));
    }
    uint64_t prog_us = time_us_64() - t;

    t = time_us_64();
    size_t bad_u = FLASH_BYTES / 4;
    for (size_t i = LO / 4; i < FLASH_BYTES / 4; i++)
        if (UNCACHED[i] != pattern((uint32_t)i, seed)) {
            bad_u = i;
            break;
        }
    uint64_t uread_us = time_us_64() - t;
    xip_cache_invalidate_all();
    t = time_us_64();
    size_t bad_c = FLASH_BYTES / 4;
    for (size_t i = LO / 4; i < FLASH_BYTES / 4; i++)
        if (CACHED[i] != pattern((uint32_t)i, seed)) {
            bad_c = i;
            break;
        }
    uint64_t cread_us = time_us_64() - t;
    uint32_t bad_s = FLASH_BYTES;
    for (uint32_t off = LO; off < FLASH_BYTES && bad_s == FLASH_BYTES; off += 64 * 1024) {
        uint32_t addr = off + (off / (64 * 1024) % 256) * 256;   // a different page each time
        spi_read(addr, buf, 256);
        const uint32_t *w = (const uint32_t *)buf;
        for (uint i = 0; i < 64; i++)
            if (w[i] != pattern(addr / 4 + i, seed)) {
                bad_s = addr + i * 4;
                break;
            }
    }
    bool ok = bad_u == FLASH_BYTES / 4 && bad_c == FLASH_BYTES / 4 && bad_s == FLASH_BYTES;
    hw_result(ok, "flash pattern", "%lu KB programmed in %.1f s; read back uncached, cached, and "
              "direct reads of 256 bytes per 64 KB (seed 0x%08lx)", (unsigned long)(area / 1024),
              (double)prog_us / 1e6, (unsigned long)seed);
    if (!ok)
        hw_info("first difference: uncached 0x%06lx, cached 0x%06lx, direct 0x%06lx "
                "(0x1000000 = none)", (unsigned long)(bad_u * 4), (unsigned long)(bad_c * 4),
                (unsigned long)bad_s);
    hw_info("flash rates: erase %.0f KB/s, program %.0f KB/s, uncached read %.2f MB/s, cached "
            "read %.2f MB/s", hw_rate(area, erase_us) / 1024,
            hw_rate(area, prog_us) / 1024, hw_rate(area, uread_us) / MB,
            hw_rate(area, cread_us) / MB);

    erase_us = erase_all();
    bad = first_unerased();
    hw_result(bad == FLASH_BYTES / 4, "flash left erased", "%lu KB erased again in %.1f s",
              (unsigned long)(area / 1024), (double)erase_us / 1e6);
#if HWCHECK_PARK
    uint32_t after = image_hash();
    hw_result(before == after, "flash park image kept", "the first %lu KB hash 0x%08lx before "
              "and 0x%08lx after", (unsigned long)(LO / 1024), (unsigned long)before,
              (unsigned long)after);
#endif
}
