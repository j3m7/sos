// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clocks`: what the hardware runs at (clocks.h, docs/design/clocks.md §4). The chip's own clocks
// are measured with the frequency counter, about 1 ms each; the buses are worked out from their
// dividers, as nothing can measure them.

#include "core/clocks.h"

#include <string.h>

#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "pico/cyw43_driver.h"

#include "core/board.h"
#include "core/settings.h"
#include "shell/shell.h"
#if SOS_HAVE_FILES
#include "files/sdcard.h"
#endif
#if SOS_BOARD_PLUS2
#include "hardware/psram.h"
#endif

// The Wi-Fi driver's PIO program takes two PIO cycles a bit (cyw43_bus_pio_spi.pio).
#define WIFI_CYCLES_PER_BIT 2u
#if CYW43_PIO_CLOCK_DIV_FRAC8 || CYW43_PIO_CLOCK_DIV_DYNAMIC
#error "clocks_board.c takes the Wi-Fi chip's divider for a whole number fixed at build time"
#endif

static uint32_t measured(clock_handle_t clk, uint fc0) {
    return clock_get_hz(clk) ? frequency_count_khz(fc0) : 0;
}

// The flash's or the PSRAM's divider: a field of 0 means 256.
static unsigned qmi_divider(uint32_t timing) {
    unsigned d = (timing & QMI_M0_TIMING_CLKDIV_BITS) >> QMI_M0_TIMING_CLKDIV_LSB;
    return d ? d : 256u;
}

static void put(shell_t *sh, const clocks_row_t *r) {
    char line[CLOCKS_LINE_MAX];
    shell_printf(sh, "%s\n", clocks_format(line, sizeof(line), r));
}

static void row(shell_t *sh, const char *name, uint32_t khz, uint32_t limit_khz, const char *source,
                unsigned divider) {
    put(sh, &(clocks_row_t){.name = name, .khz = khz, .limit_khz = limit_khz, .source = source,
                            .divider = divider});
}

static void show(shell_t *sh) {
    char line[CLOCKS_LINE_MAX];
    uint32_t sys = measured(clk_sys, CLOCKS_FC0_SRC_VALUE_CLK_SYS);
    uint32_t peri = measured(clk_peri, CLOCKS_FC0_SRC_VALUE_CLK_PERI);
    shell_printf(sh, "%s\n", clocks_heading(line, sizeof(line)));
    row(sh, "sys", sys, CLOCKS_LIMIT_SYS_KHZ, "crystal, system PLL", 0);
    unsigned div = qmi_divider(qmi_hw->m[0].timing);
    row(sh, "flash", clocks_divided(sys, div), CLOCKS_LIMIT_FLASH_KHZ, "sys", div);
#if SOS_BOARD_PLUS2
    if (psram_is_available()) {
        div = qmi_divider(qmi_hw->m[1].timing);
        row(sh, "psram", clocks_divided(sys, div), CLOCKS_LIMIT_PSRAM_KHZ, "sys", div);
    }
#endif
    div = CYW43_PIO_CLOCK_DIV_INT * WIFI_CYCLES_PER_BIT;
    row(sh, "wifi", board_radio_ok() ? clocks_divided(sys, div) : 0, CLOCKS_LIMIT_WIFI_KHZ, "sys",
        div);
    row(sh, "peri", peri, 0, "sys", 0);
#if SOS_HAVE_FILES
    // Before a card has been started, card.khz is the most it will be given, which the SPI block may
    // not be able to make: show what it would come to.
    sdcard_counters_t card;
    sdcard_counters(&card);
    uint32_t from = clock_get_hz(clk_peri) / 1000u;
    div = clocks_spi_divider(from, card.khz);
    put(sh, &(clocks_row_t){.name = "sd", .khz = clocks_divided(from, div),
                            .limit_khz = CLOCKS_LIMIT_SD_KHZ, .source = "peri", .divider = div,
                            .asked_khz = settings()->sd_clock ? settings()->sd_clock * 100u
                                                              : CLOCKS_ASKED_DEFAULT,
                            .note = card.slowed_from_khz ? "slowed after errors" : NULL});
#endif
    row(sh, "usb", measured(clk_usb, CLOCKS_FC0_SRC_VALUE_CLK_USB), 0, "crystal, USB PLL", 0);
    row(sh, "adc", measured(clk_adc, CLOCKS_FC0_SRC_VALUE_CLK_ADC), 0, "crystal, USB PLL", 0);
    row(sh, "ref", clock_get_hz(clk_ref) / 1000u, 0, "crystal", 0);
}

void clocks_command(shell_t *sh, char *args) {
    char *name = args ? strtok(args, " ") : NULL;
    char *value = name ? strtok(NULL, " ") : NULL;
    bool more = value && strtok(NULL, " ");
    if (!name) {
        show(sh);
        return;
    }
#if SOS_HAVE_FILES
    // `clocks default` is every clock that can be set: the card's is the only one so far.
    unsigned tenths = 0;
    if (!strcmp(name, "default") && !value) {
        sdcard_clock_set(sh, 0);
        return;
    }
    if (!strcmp(name, "sd") && value && !more &&
        (!strcmp(value, "default") ||
         clocks_parse(value, CONFIG_SD_CLOCK_MIN, CONFIG_SD_CLOCK_MAX, &tenths))) {
        sdcard_clock_set(sh, tenths);
        return;
    }
    shell_eprintf(sh, "usage: clocks [sd <MHz, 1 to 75, at most one decimal> | sd default | "
                      "default]\n");
#else
    (void)more;
    shell_eprintf(sh, "usage: clocks\n");
#endif
    shell_job_failed(sh);
}
