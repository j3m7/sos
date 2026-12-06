// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// hwcheck: a hardware check for the Pimoroni Pico Plus 2 W (README.md). It waits for a terminal
// on USB serial, then runs the checks; a line holding a number runs that many passes (loop
// mode). Every pass ends with "RESULT: PASS" or "RESULT: FAIL", and a run of several passes
// with a "SUMMARY:" line. Nothing here writes OTP: the chip's ids are read, never set.

#include "hwcheck.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "hardware/clocks.h"
#include "hardware/flash.h"
#include "hardware/structs/sysinfo.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"

static uint checks, fails;

void hw_result(bool ok, const char *name, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("%s %s: ", ok ? "PASS" : "FAIL", name);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    checks++;
    fails += !ok;
}

void hw_info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("info: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

// The revision's name from the chip's revision field and the boot ROM version, as SOS names it
// (src/core/chipinfo.c).
static const char *revision_name(unsigned chip, unsigned rom) {
    if (chip == 2 && rom == 2)
        return "A2";
    if (chip == 3 && rom == 3)
        return "A3";
    if (chip == 3 && rom == 4)
        return "A4";
    return "unknown";
}

void hw_chip_checks(void) {
    unsigned chip = rp2350_chip_version(), rom = rp2350_rom_version();
    uint32_t id = sysinfo_hw->chip_id;
    bool qfn60 = sysinfo_hw->package_sel & SYSINFO_PACKAGE_SEL_BITS;
    char uid[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    pico_get_unique_board_id_string(uid, sizeof uid);

    hw_info("chip id register 0x%08lx (manufacturer 0x%03lx, part 0x%04lx, revision %lu)",
            (unsigned long)id, (unsigned long)(id >> 1 & 0x7ff), (unsigned long)(id >> 12 & 0xffff),
            (unsigned long)(id >> 28));
    hw_info("unique id %s (read from OTP; nothing is written)", uid);
    hw_info("clocks: sys %lu Hz, peri %lu Hz, usb %lu Hz, ref %lu Hz",
            (unsigned long)clock_get_hz(clk_sys), (unsigned long)clock_get_hz(clk_peri),
            (unsigned long)clock_get_hz(clk_usb), (unsigned long)clock_get_hz(clk_ref));
    // dev-3 is an RP2350B A4: the package and the revision are what this board should have.
    hw_result(!qfn60, "chip package", "%s", qfn60 ? "QFN60 (RP2350A), expected QFN80"
                                                   : "QFN80 (RP2350B)");
    hw_result(chip == 3 && rom == 4, "chip revision", "RP2350 %s (revision %u, ROM %u)%s",
              revision_name(chip, rom), chip, rom, chip == 3 && rom == 4 ? "" : ", expected A4");
}

// One pass of everything. Wi-Fi goes last: its driver is shut down again before the next
// pass's flash test, so nothing runs in the background while the flash isn't readable.
static bool run_pass(uint pass, uint passes) {
    checks = fails = 0;
    printf("\n=== pass %u of %u ===\n", pass, passes);
    uint64_t t = time_us_64();
    hw_chip_checks();
    hw_psram_checks(pass);
    hw_flash_checks(pass);
    hw_wifi_checks();
    printf("RESULT: %s (pass %u: %u checks, %u failed, %.1f s)\n", fails ? "FAIL" : "PASS", pass,
           checks, fails, (double)(time_us_64() - t) / 1e6);
    return !fails;
}

static void run(uint passes) {
    uint bad = 0;
    for (uint p = 1; p <= passes; p++)
        bad += !run_pass(p, passes);
    if (passes > 1)
        printf("SUMMARY: %s (%u passes, %u failed)\n", bad ? "FAIL" : "PASS", passes, bad);
}

// A line from the terminal: a number of passes, empty for one, or 0 for a line holding '?' (only
// the prompt again: run.py asks so, having missed the first). Waits as long as it takes.
static uint read_passes(void) {
    char line[16];
    size_t n = 0;
    bool ask = false;
    for (;;) {
        int c = getchar();
        if (c == '\r' || c == '\n')
            break;
        ask |= c == '?';
        if (c >= '0' && c <= '9' && n + 1 < sizeof line)
            line[n++] = (char)c;
    }
    if (ask)
        return 0;
    line[n] = 0;
    long v = n ? strtol(line, NULL, 10) : 1;
    return v < 1 ? 1 : v > 10000 ? 10000 : (uint)v;
}

int main(void) {
    stdio_init_all();
    // A RAM-only image never went through a flash boot: set up a plain serial XIP mode, as the
    // SDK asks of PICO_NO_FLASH images before any flash call (hardware/flash.h).
    flash_start_xip();
    while (!stdio_usb_connected())
        sleep_ms(50);
    sleep_ms(200);
    printf("\nhwcheck for the Pimoroni Pico Plus 2 W (RP2350B, 16 MB flash, 8 MB PSRAM, RM2)\n"
           "runs from RAM; erases and writes ALL of the flash, which is left erased\n");
    for (;;) {
        printf("\nready: a number and Enter runs that many passes, Enter alone runs one\n");
        uint passes = read_passes();
        if (passes)
            run(passes);
    }
}
