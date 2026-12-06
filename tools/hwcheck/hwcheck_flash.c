// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: the 16 MB QSPI flash. The image runs from RAM, so all of it can be erased and written:
//
//   1. the JEDEC id (9Fh), the size from SFDP (5Ah), the flash's own unique id (4Bh);
//   2. erase everything, check it reads 0xFF;
//   3. a marker at the start of every 1 MB: a part smaller than 16 MB that ignores the top
//      address bits shows a later marker where an earlier one should be;
//   4. program all 16 MB with a pattern that depends on each word's address and the pass, then
//      read it back three ways: the uncached XIP window, the cached one, and direct reads (03h
//      through flash_do_cmd) of 256 bytes in every 64 KB;
//   5. erase everything again, so the board is left as it came (no image: it starts in BOOTSEL).
//
// Rates are printed for the erase, the program and the reads. XIP here is the boot ROM's plain
// serial mode (flash_start_xip() in hwcheck.c), so the read rates are not what a flash boot gets.

#include "hwcheck.h"

#include <string.h>

#include "hardware/flash.h"
#include "hardware/xip_cache.h"
#include "pico/stdlib.h"

#define MB (1024u * 1024u)
#define FLASH_BYTES (16u * MB)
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
    flash_do_cmd(tx, rx, 4 + n);
    memcpy(out, rx + 4, n);
}

// SFDP: the header at 0 points to the basic parameter table, whose second word is the density
// in bits (JESD216).
static uint32_t sfdp_bytes(void) {
    uint8_t tx[5 + 16] = {0x5a, 0, 0, 0, 0}, rx[5 + 16];
    flash_do_cmd(tx, rx, sizeof tx);
    const uint8_t *h = rx + 5;
    if (memcmp(h, "SFDP", 4))
        return 0;
    uint32_t table = h[12] | (uint32_t)h[13] << 8 | (uint32_t)h[14] << 16;
    uint8_t tx2[5 + 8] = {0x5a, (uint8_t)(table >> 16), (uint8_t)(table >> 8), (uint8_t)table, 0};
    uint8_t rx2[5 + 8];
    flash_do_cmd(tx2, rx2, sizeof tx2);
    uint32_t density = rx2[9] | (uint32_t)rx2[10] << 8 | (uint32_t)rx2[11] << 16 |
                       (uint32_t)rx2[12] << 24;
    if (density & 0x80000000u)
        return (density & 0x7fffffffu) >= 35 ? 0 : (uint32_t)(1ull << (density & 0x7fffffffu)) / 8;
    return (density + 1) / 8;
}

static void ids(void) {
    uint8_t tx[4] = {0x9f, 0, 0, 0}, rx[4];
    flash_do_cmd(tx, rx, sizeof tx);
    uint32_t jedec_bytes = rx[3] >= 10 && rx[3] < 32 ? 1u << rx[3] : 0;
    hw_result(jedec_bytes == FLASH_BYTES, "flash jedec id",
              "manufacturer 0x%02x, type 0x%02x, capacity 0x%02x (%lu KB; %lu KB expected)", rx[1],
              rx[2], rx[3], (unsigned long)(jedec_bytes / 1024), (unsigned long)(FLASH_BYTES / 1024));
    uint32_t sfdp = sfdp_bytes();
    hw_result(sfdp == FLASH_BYTES, "flash sfdp size", "%lu KB", (unsigned long)(sfdp / 1024));
    uint8_t uid[FLASH_UNIQUE_ID_SIZE_BYTES];
    flash_get_unique_id(uid);
    hw_info("flash unique id %02x%02x%02x%02x%02x%02x%02x%02x", uid[0], uid[1], uid[2], uid[3],
            uid[4], uid[5], uid[6], uid[7]);
}

// Erase all of it, 1 MB at a time; the time in microseconds.
static uint64_t erase_all(void) {
    uint64_t t = time_us_64();
    for (uint32_t off = 0; off < FLASH_BYTES; off += MB)
        flash_range_erase(off, MB);
    return time_us_64() - t;
}

// The first word of the whole flash that isn't 0xFFFFFFFF, or FLASH_BYTES / 4.
static size_t first_unerased(void) {
    for (size_t i = 0; i < FLASH_BYTES / 4; i++)
        if (UNCACHED[i] != 0xffffffffu)
            return i;
    return FLASH_BYTES / 4;
}

static uint32_t pattern(uint32_t word, uint32_t seed) {
    return hw_mix(word ^ seed);
}

static bool markers(uint32_t seed) {
    for (uint32_t k = 0; k < FLASH_BYTES / MB; k++) {
        uint32_t *w = (uint32_t *)buf;
        for (uint i = 0; i < FLASH_PAGE_SIZE / 4; i++)
            w[i] = hw_mix(k ^ seed ^ 0x6d61726bu);
        flash_range_program(k * MB, buf, FLASH_PAGE_SIZE);
    }
    bool ok = true;
    for (uint32_t k = 0; k < FLASH_BYTES / MB; k++) {
        uint32_t got = UNCACHED[k * MB / 4], want = hw_mix(k ^ seed ^ 0x6d61726bu);
        if (got != want) {
            hw_info("marker at %lu MB reads 0x%08lx, wrote 0x%08lx", (unsigned long)k,
                    (unsigned long)got, (unsigned long)want);
            ok = false;
        }
    }
    // Erase the marker sectors again for the pattern.
    for (uint32_t k = 0; k < FLASH_BYTES / MB; k++)
        flash_range_erase(k * MB, FLASH_SECTOR_SIZE);
    return ok;
}

void hw_flash_checks(uint pass) {
    uint32_t seed = hw_mix(0x85ebca6bu * pass + 1);
    ids();

    uint64_t erase_us = erase_all();
    size_t bad = first_unerased();
    hw_result(bad == FLASH_BYTES / 4, "flash erase", "16 MB erased in %.1f s, all 0xff",
              (double)erase_us / 1e6);
    if (bad != FLASH_BYTES / 4)
        hw_info("first word not erased at 0x%06lx", (unsigned long)(bad * 4));

    hw_result(markers(seed), "flash 1 MB markers", "16 markers, each read back at its own MB "
              "(no aliasing)");

    uint64_t t = time_us_64();
    for (uint32_t off = 0; off < FLASH_BYTES; off += FLASH_SECTOR_SIZE) {
        uint32_t *w = (uint32_t *)buf;
        for (uint i = 0; i < FLASH_SECTOR_SIZE / 4; i++)
            w[i] = pattern(off / 4 + i, seed);
        flash_range_program(off, buf, FLASH_SECTOR_SIZE);
    }
    uint64_t prog_us = time_us_64() - t;

    t = time_us_64();
    size_t bad_u = FLASH_BYTES / 4;
    for (size_t i = 0; i < FLASH_BYTES / 4; i++)
        if (UNCACHED[i] != pattern((uint32_t)i, seed)) {
            bad_u = i;
            break;
        }
    uint64_t uread_us = time_us_64() - t;
    xip_cache_invalidate_all();
    t = time_us_64();
    size_t bad_c = FLASH_BYTES / 4;
    for (size_t i = 0; i < FLASH_BYTES / 4; i++)
        if (CACHED[i] != pattern((uint32_t)i, seed)) {
            bad_c = i;
            break;
        }
    uint64_t cread_us = time_us_64() - t;
    uint32_t bad_s = FLASH_BYTES;
    for (uint32_t off = 0; off < FLASH_BYTES && bad_s == FLASH_BYTES; off += 64 * 1024) {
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
    hw_result(ok, "flash pattern", "16 MB programmed in %.1f s; read back uncached, cached, and "
              "256 direct reads of 256 bytes (seed 0x%08lx)", (double)prog_us / 1e6,
              (unsigned long)seed);
    if (!ok)
        hw_info("first difference: uncached 0x%06lx, cached 0x%06lx, direct 0x%06lx "
                "(0x1000000 = none)", (unsigned long)(bad_u * 4), (unsigned long)(bad_c * 4),
                (unsigned long)bad_s);
    hw_info("flash rates: erase %.0f KB/s, program %.0f KB/s, uncached read %.1f MB/s, cached "
            "read %.1f MB/s", hw_mbps(FLASH_BYTES, erase_us) * 1000,
            hw_mbps(FLASH_BYTES, prog_us) * 1000, hw_mbps(FLASH_BYTES, uread_us),
            hw_mbps(FLASH_BYTES, cread_us));

    erase_us = erase_all();
    bad = first_unerased();
    hw_result(bad == FLASH_BYTES / 4, "flash left erased", "16 MB erased again in %.1f s",
              (double)erase_us / 1e6);
}
