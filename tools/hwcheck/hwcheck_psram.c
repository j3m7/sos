// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: the PSRAM on QMI chip select 1 (GPIO47 on the Pico Plus 2 W, PICO_PSRAM_CS_PIN in the
// SDK's board header).
//
// The setup is the SDK's published sequence (pico-sdk 2.3.1, src/rp2_common/hardware_psram:
// psram_detect_size() and runtime_init_setup_psram()): the CS pin to XIP_CS1, the chip's ID read
// with command 9Fh (byte 5 the known-good-die code, 0x5D; byte 6 the density), the size into
// flash_devinfo, then psram_configure_params() and psram_reinitialize(), which puts the chip in
// quad mode (35h) with EBh reads and 38h writes. The SDK's runtime setup is off in this build
// (PICO_RUNTIME_SKIP_INIT_PSRAM) so that each step is done, and reported, here; the ID read is
// done again here, the same way, only to print the raw bytes.
//
// Then the checks, through the cached window (0x11000000) and the uncached one (0x15000000):
// the size by aliasing, walking ones and zeros, every word holding its own address, a
// pseudo-random fill, byte and halfword writes, and the rates.

#include "hwcheck.h"

#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/psram.h"
#include "hardware/xip_cache.h"
#include "pico/stdlib.h"

#define MB (1024u * 1024u)
#define WINDOW (16u * MB)       // CS1's XIP window: the largest PSRAM the QMI can address
#define EXPECTED (8u * MB)      // the board's PSRAM (PICO_PSRAM_SIZE_BYTES)

#define CACHED ((volatile uint32_t *)(XIP_BASE + WINDOW))
#define UNCACHED ((volatile uint32_t *)(XIP_NOCACHE_NOALLOC_BASE + WINDOW))

static size_t psram_bytes;      // the size found by aliasing, once set up

// Writes made through the cached window reach the chip; the next cached reads come from it.
static void cache_flush(void) {
    xip_cache_clean_all();
    xip_cache_invalidate_all();
}

static bool setup(void) {
    gpio_set_function(PICO_PSRAM_CS_PIN, GPIO_FUNC_XIP_CS1);
    flash_devinfo_set_cs_gpio(1, PICO_PSRAM_CS_PIN);

    // The ID, as psram_detect_size() reads it: a non-zero CS1 size so the boot ROM's XIP exit
    // sequence reaches the chip, then 9Fh and seven no-ops.
    flash_devinfo_size_t prev = flash_devinfo_get_cs_size(1);
    flash_devinfo_set_cs_size(1, FLASH_DEVINFO_SIZE_8K);
    uint8_t tx[8] = {0x9f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, rx[8] = {0};
    flash_do_cmd_cs(tx, rx, sizeof tx, 1);
    flash_devinfo_set_cs_size(1, prev);
    hw_result(rx[5] == 0x5d, "psram id",
              "%02x %02x %02x %02x %02x %02x %02x %02x: known good die 0x%02x (0x5d expected), "
              "density 0x%02x", rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6], rx[7], rx[5],
              rx[6]);

    size_t sdk = psram_detect_size();
    hw_result(sdk == EXPECTED, "psram detect", "psram_detect_size() says %u KB (%u KB expected)",
              (unsigned)(sdk / 1024), EXPECTED / 1024);
    if (!sdk)
        return false;

    flash_devinfo_set_cs_size(1, flash_devinfo_bytes_to_size(sdk));
    int c = psram_configure_params(PICO_DEFAULT_PSRAM_MAX_FREQ, PICO_DEFAULT_PSRAM_MAX_SELECT,
                                   PICO_DEFAULT_PSRAM_MIN_DESELECT);
    int r = c == PICO_OK ? psram_reinitialize() : c;
    hw_result(c == PICO_OK && r == PICO_OK, "psram setup",
              "psram_configure_params(%u MHz, select %u ns, deselect %u ns) %d, "
              "psram_reinitialize() %d", PICO_DEFAULT_PSRAM_MAX_FREQ / 1000000,
              PICO_DEFAULT_PSRAM_MAX_SELECT, PICO_DEFAULT_PSRAM_MIN_DESELECT, c, r);
    return c == PICO_OK && r == PICO_OK;
}

// The size: a word written at 1, 2, 4 and 8 MB that shows up at 0 means the chip ignores that
// address bit. None of them: the chip fills the whole 16 MB window.
static size_t size_by_aliasing(void) {
    for (uint k = 20; k < 24; k++) {
        uint32_t off = 1u << k, mark = 0xa5a50000u | k;
        UNCACHED[0] = 0;
        UNCACHED[off / 4] = mark;
        if (UNCACHED[0] == mark)
            return off;
    }
    return WINDOW;
}

static bool walking_bits(void) {
    // Word 0 and the last word: the data lines, at both ends of the address range.
    uint32_t words[2] = {0, (uint32_t)(psram_bytes / 4 - 1)};
    for (uint w = 0; w < 2; w++)
        for (uint b = 0; b < 32; b++) {
            UNCACHED[words[w]] = 1u << b;
            if (UNCACHED[words[w]] != 1u << b)
                return false;
            UNCACHED[words[w]] = ~(1u << b);
            if (UNCACHED[words[w]] != ~(1u << b))
                return false;
        }
    return true;
}

// The first of the n words of win that differs from want, or n. want is an expression of i_,
// the word's index.
#define FIRST_BAD(win, n, want) ({                         \
    size_t i_ = 0;                                         \
    for (; i_ < (n); i_++)                                 \
        if ((win)[i_] != (want))                           \
            break;                                         \
    i_;                                                    \
})

void hw_psram_checks(uint pass) {
    static bool up;
    if (!up) {
        hw_flash_quiet_begin();         // the PSRAM's ID and setup go through the QMI, out of XIP
        bool ok = setup();
        hw_flash_quiet_end();
        if (!ok)
            return;
        up = true;
        psram_bytes = size_by_aliasing();
        hw_result(psram_bytes == EXPECTED, "psram size", "%u KB by aliasing (%u KB expected)",
                  (unsigned)(psram_bytes / 1024), EXPECTED / 1024);
    }
    size_t words = psram_bytes / 4;
    uint32_t seed = hw_mix(0x9e3779b9u * pass);

    hw_result(walking_bits(), "psram walking bits", "ones and zeros through 32 data bits");

    // Each word its own address: written uncached, read back cached, so it checks both windows
    // and every address line.
    for (size_t i = 0; i < words; i++)
        UNCACHED[i] = (uint32_t)(i * 4);
    cache_flush();
    size_t bad = FIRST_BAD(CACHED, words, (uint32_t)(i_ * 4));
    hw_result(bad == words, "psram address in address", "%u words, written uncached, read "
              "cached%s", (unsigned)words, bad == words ? "" : ": a word differs");
    if (bad != words)
        hw_info("first difference at 0x%08lx: 0x%08lx", (unsigned long)(bad * 4),
                (unsigned long)CACHED[bad]);

    // A pseudo-random fill, written cached (timed), read back uncached, then cached (timed).
    uint64_t t = time_us_64();
    for (size_t i = 0; i < words; i++)
        CACHED[i] = hw_mix((uint32_t)i ^ seed);
    xip_cache_clean_all();
    uint64_t write_us = time_us_64() - t;
    bad = FIRST_BAD(UNCACHED, words, hw_mix((uint32_t)i_ ^ seed));
    xip_cache_invalidate_all();
    t = time_us_64();
    size_t bad2 = FIRST_BAD(CACHED, words, hw_mix((uint32_t)i_ ^ seed));
    uint64_t read_us = time_us_64() - t;
    hw_result(bad == words && bad2 == words, "psram pattern", "%u KB written cached, read "
              "uncached and cached (seed 0x%08lx)", (unsigned)(psram_bytes / 1024),
              (unsigned long)seed);
    if (bad != words || bad2 != words)
        hw_info("first difference at 0x%08lx uncached, 0x%08lx cached", (unsigned long)(bad * 4),
                (unsigned long)(bad2 * 4));

    // Byte and halfword writes, read as words: 64 KB of each.
    volatile uint8_t *b8 = (volatile uint8_t *)UNCACHED;
    volatile uint16_t *b16 = (volatile uint16_t *)(XIP_NOCACHE_NOALLOC_BASE + WINDOW + 65536);
    for (uint32_t i = 0; i < 65536; i++)
        b8[i] = (uint8_t)hw_mix(i ^ seed);
    for (uint32_t i = 0; i < 32768; i++)
        b16[i] = (uint16_t)hw_mix(i ^ ~seed);
    bool narrow = true;
    for (uint32_t w = 0; w < 16384 && narrow; w++) {
        uint32_t want8 = 0, want16;
        for (uint j = 0; j < 4; j++)
            want8 |= (uint32_t)(uint8_t)hw_mix((w * 4 + j) ^ seed) << (8 * j);
        want16 = (uint16_t)hw_mix((w * 2) ^ ~seed) | (uint32_t)(uint16_t)hw_mix((w * 2 + 1) ^ ~seed)
                                                        << 16;
        narrow = UNCACHED[w] == want8 && UNCACHED[16384 + w] == want16;
    }
    hw_result(narrow, "psram 8/16-bit writes", "64 KB of bytes and 64 KB of halfwords, read as "
              "words");

    // Uncached rates on 1 MB (each access is its own transfer, so they are much lower).
    t = time_us_64();
    for (size_t i = 0; i < MB / 4; i++)
        UNCACHED[i] = (uint32_t)i;
    uint64_t uw = time_us_64() - t;
    t = time_us_64();
    uint32_t sum = 0;
    for (size_t i = 0; i < MB / 4; i++)
        sum += UNCACHED[i];
    uint64_t ur = time_us_64() - t;
    hw_info("psram rates: cached write %.1f MB/s, cached read %.1f MB/s, uncached write %.1f MB/s, "
            "uncached read %.1f MB/s (sum %08lx)", hw_rate(psram_bytes, write_us) / MB,
            hw_rate(psram_bytes, read_us) / MB, hw_rate(MB, uw) / MB, hw_rate(MB, ur) / MB,
            (unsigned long)sum);
}
