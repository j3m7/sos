// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clocks`: what the hardware runs at (clocks.h, docs/design/clocks.md §4). The chip's own clocks
// are measured with the frequency counter, about 1 ms each; the buses are worked out from their
// dividers, as nothing can measure them.

#include "core/clocks.h"

#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "pico/cyw43_driver.h"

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

static void row(shell_t *sh, const char *name, uint32_t khz, uint32_t limit_khz, const char *source,
                unsigned divider) {
    char line[CLOCKS_LINE_MAX];
    clocks_row_t r = {name, khz, limit_khz, source, divider};
    shell_printf(sh, "%s\n", clocks_format(line, sizeof(line), &r));
}

void clocks_command(shell_t *sh, char *args) {
    if (args) {
        shell_eprintf(sh, "usage: clocks\n");
        shell_job_failed(sh);
        return;
    }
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
    row(sh, "wifi", clocks_divided(sys, div), CLOCKS_LIMIT_WIFI_KHZ, "sys", div);
    row(sh, "peri", peri, 0, "sys", 0);
#if SOS_HAVE_FILES
    // Before the card has been started, the clock it will be given: the most asked for.
    sdcard_counters_t card;
    sdcard_counters(&card);
    row(sh, "sd", card.khz, CLOCKS_LIMIT_SD_KHZ, "peri",
        card.khz ? (clock_get_hz(clk_peri) / 1000u + card.khz / 2u) / card.khz : 0);
#endif
    row(sh, "usb", measured(clk_usb, CLOCKS_FC0_SRC_VALUE_CLK_USB), 0, "crystal, USB PLL", 0);
    row(sh, "adc", measured(clk_adc, CLOCKS_FC0_SRC_VALUE_CLK_ADC), 0, "crystal, USB PLL", 0);
    row(sh, "ref", clock_get_hz(clk_ref) / 1000u, 0, "crystal", 0);
}
