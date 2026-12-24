// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clocks`: what the hardware runs at (clocks.h, docs/design/clocks.md §4). The chip's own clocks
// are measured with the frequency counter, about 1 ms each; the buses are worked out from their
// dividers, as nothing can measure them.

#include "core/clocks.h"

#include <stdio.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/pll.h"
#include "hardware/structs/powman.h"
#include "hardware/structs/qmi.h"
#include "hardware/sync.h"
#include "hardware/uart.h"
#include "pico/cyw43_driver.h"
#include "pico/stdlib.h"

#include "core/board.h"
#include "core/flashop.h"
#include "core/health.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/resetwhy.h"
#include "core/wdog.h"
#include "net/wifi.h"
#include "core/settings.h"
#include "shell/shell.h"
#include "time/rtc.h"
#if SOS_HAVE_FILES
#include "files/sdcard.h"
#endif
#if SOS_BOARD_PLUS2
#include "hardware/psram.h"
#endif

// The Wi-Fi driver's PIO program takes two PIO cycles a bit (cyw43_bus_pio_spi.pio).
#define WIFI_CYCLES_PER_BIT 2u
#if !CYW43_PIO_CLOCK_DIV_DYNAMIC || !PICO_CLOCK_ADJUST_PERI_CLOCK_WITH_SYS_CLOCK
#error "clocks_board.c sets the Wi-Fi divider at boot, and clk_peri with clk_sys (CMakeLists.txt)"
#endif

// Only the Pico Plus 2 W has been tried above 150 MHz (docs/design/clocks.md §3).
#define CAN_SET_SYS SOS_BOARD_PLUS2

// POWMAN scratch 6 (glitchdet.c lists who has the others): the clock over 150 MHz this run was
// started at, until the run is stable. A watchdog, fault or glitch detector reset keeps it.
#define REG_MARKER   (powman_hw->scratch[6])
#define MAGIC_MARKER 0x434b0000u        // "CK"; below it gave_up_t, then the MHz, a byte each
#define MARKER_WHY_LSB 8

static unsigned running_mhz = CLOCKS_DEFAULT_SYS_MHZ;
static unsigned wifi_div = CYW43_PIO_CLOCK_DIV_INT;
static uint8_t used_psram, used_wifi;   // the settings this boot used
static bool on_trial, settled, giving_up;
static unsigned failed_here;            // MHz: this start found that the clock had failed

// --- the switch, once, at boot -------------------------------------------------------------------

#if SOS_BOARD_PLUS2
static uint32_t psram_cap_hz(void) {
    return (settings()->psram_clock ? settings()->psram_clock : CLOCKS_LIMIT_PSRAM_KHZ / 1000u) *
           1000000u;
}

// The PSRAM's timing for the clock now running, by the SDK's rule. Its registers are written as
// after every flash write: the cache cleaned first, then both chips started again.
static void psram_retime(uint32_t max_hz) {
    psram_configure_params(max_hz, PICO_DEFAULT_PSRAM_MAX_SELECT, PICO_DEFAULT_PSRAM_MIN_DESELECT);
    psram_reinitialize();
}

// A timing that holds at every clock the switch passes through, 48 to 218 MHz: a divider of 4,
// chip select held at most 6 x 64 cycles (8 us at 48 MHz), and 8 cycles between (36 ns at 218).
static void psram_go_slow(void) {
    psram_set_params(4, 4, 6, 8);
    psram_reinitialize();
}
#endif

// Before Wi-Fi, the card, core 1 and the glitch detector: nothing else is running, and interrupts
// are off, so nothing touches the PSRAM in between.
static void switch_sys(unsigned mhz) {
    uint32_t vco;
    unsigned div1, div2;
    if (!clocks_sys_pll(mhz, &vco, &div1, &div2))
        return;
    stdio_flush();
#ifdef uart_default
    uart_default_tx_wait_blocking();
#endif
    uint32_t irq = save_and_disable_interrupts();
#if SOS_BOARD_PLUS2
    if (psram_is_available())
        psram_go_slow();
#endif
    // The SDK runs this one, for video output, from clk_sys at boot: it would go up too, over its
    // own rating, and the SDK's record of it would stay at 150 MHz. Nothing here uses it.
    clock_stop(clk_hstx);
    set_sys_clock_pll(vco, div1, div2);         // and clk_peri with it
#if SOS_BOARD_PLUS2
    if (psram_is_available())
        psram_retime(psram_cap_hz());
#endif
#ifdef uart_default
    uart_set_baudrate(uart_default, PICO_DEFAULT_UART_BAUD_RATE);
#endif
    restore_interrupts(irq);
    rtc_clock_changed();                        // its bus was set up at 150 MHz
    running_mhz = mhz;
}

static bool crashed(void) {
    switch (resetwhy()) {
    case RESETWHY_WATCHDOG:
    case RESETWHY_FAULT:
    case RESETWHY_STACK_SMASH:
    case RESETWHY_GLITCH:
        return true;
    default:
        return false;
    }
}

// Why a run was given up. In the marker, for the next boot to log: no log file is open yet when most
// of these happen, and the log in RAM goes with the reset.
typedef enum { GAVE_UP_NOT, GAVE_UP_CLOCKS, GAVE_UP_PSRAM, GAVE_UP_TRNG, GAVE_UP_WIFI } gave_up_t;
static const char *const gave_up_words[] = {
    [GAVE_UP_CLOCKS] = "the 'clocks' check failed",
    [GAVE_UP_PSRAM] = "the 'psram' check failed",
    [GAVE_UP_TRNG] = "the 'trng' check failed",
    [GAVE_UP_WIFI] = "the Wi-Fi chip didn't start",
};

// This run can't go on at its clock: back to 150 MHz, by a reset. Only once the setting says that
// the clock failed, or this would go round for ever; if that can't be saved, the board runs on.
static void give_up(gave_up_t why) {
    // On trial it is saved so already.
    if (!on_trial && settings_set(sys_clock, clocks_sys_store(running_mhz, CLOCKS_TRIED)))
        return;
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "clocks: %s at %u MHz: resetting, to run at 150",
            gave_up_words[why], running_mhz);
    giving_up = true;
    REG_MARKER = MAGIC_MARKER | (uint32_t)why << MARKER_WHY_LSB | running_mhz;
    stdio_flush();
    wdog_reboot();
}

void clocks_boot(void) {
    const sos_config_t *c = settings();
    uint32_t reg = REG_MARKER;
    unsigned marker = (reg & 0xffff0000u) == MAGIC_MARKER ? reg & 0xffu : 0;
    unsigned why = marker ? reg >> MARKER_WHY_LSB & 0xffu : GAVE_UP_NOT;
    REG_MARKER = 0;
    used_psram = c->psram_clock;
    used_wifi = c->wifi_clock;
    clocks_boot_t b = clocks_boot_decide(CAN_SET_SYS ? c->sys_clock : 0, marker, crashed());
    // Firmware on trial (docs/design/ota.md §6) runs at 150 MHz: what became of a higher clock
    // couldn't be saved, and the older image would take this one's crash for the clock's.
    if (flashop_holding() && b.mhz != CLOCKS_DEFAULT_SYS_MHZ) {
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "clocks: sys: 150 MHz while the firmware is on trial, "
                "%u from the next start after it", b.mhz);
        b = (clocks_boot_t){.mhz = CLOCKS_DEFAULT_SYS_MHZ, .store = c->sys_clock};
    }
    // Why, if the run that failed was the last one: later boots say only that it did.
    const char *cause = why && why < count_of(gave_up_words) ? gave_up_words[why]
                        : marker && crashed() ? resetwhy_name(resetwhy()) : NULL;
    if (b.failed_now || (CAN_SET_SYS && clocks_sys_proof(c->sys_clock) == CLOCKS_TRIED))
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "clocks: sys: %u MHz failed%s%s%s: running at 150 "
                "MHz until 'clocks sys' sets it again", clocks_sys_mhz(c->sys_clock),
                cause ? " (" : "", cause ? cause : "", cause ? ")" : "");
    if (b.failed_now)
        failed_here = clocks_sys_mhz(c->sys_clock);
    if (CAN_SET_SYS && b.store != c->sys_clock) {
        uint8_t was = c->sys_clock;
        if (settings_set(sys_clock, b.store) && b.trial) {
            // Without the record that a trial began, a failed one would be tried for ever.
            b.mhz = CLOCKS_DEFAULT_SYS_MHZ;
            b.trial = false;
            log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "clocks: not switched to %u MHz: the trial couldn't "
                    "be recorded", clocks_sys_mhz(was));
        }
    }
    if (b.mhz != CLOCKS_DEFAULT_SYS_MHZ) {
        REG_MARKER = MAGIC_MARKER | b.mhz;
        switch_sys(b.mhz);
        on_trial = b.trial;
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "clocks: sys at %u MHz%s", running_mhz,
                on_trial ? ", on trial for its first 3 minutes" : "");
        // Passed at 150 MHz a moment ago (health_boot()): again at this clock, before anything uses
        // the memory or a random number made at it.
        static const struct {
            const char *name;
            gave_up_t why;
        } again[] = {{"clocks", GAVE_UP_CLOCKS}, {"psram", GAVE_UP_PSRAM}, {"trng", GAVE_UP_TRNG}};
        for (unsigned i = 0; i < count_of(again); i++) {
            health_run_now(again[i].name);
            if (health_failing(again[i].name))
                give_up(again[i].why);
        }
    }
#if SOS_BOARD_PLUS2
    else if (c->psram_clock && psram_is_available()) {
        uint32_t irq = save_and_disable_interrupts();
        psram_retime(psram_cap_hz());
        restore_interrupts(irq);
    }
#endif
    if (clocks_failed_mhz())
        health_run_now("clocks");               // it says so from here on
    wifi_div = clocks_wifi_divider(running_mhz, c->wifi_clock ? c->wifi_clock
                                                              : CLOCKS_DEFAULT_WIFI_MHZ);
    cyw43_set_pio_clkdiv_int_frac8(wifi_div, 0);
}

// --- after the switch ----------------------------------------------------------------------------

// The setting is still the one this run was started with (not set again, nor reset, meanwhile).
static bool setting_is_ours(void) {
    return clocks_sys_mhz(settings()->sys_clock) == running_mhz &&
           clocks_sys_proof(settings()->sys_clock) == (on_trial ? CLOCKS_TRIED : CLOCKS_GOOD);
}

void clocks_poll(void) {
    if (settled || running_mhz == CLOCKS_DEFAULT_SYS_MHZ)
        return;
    uint64_t due = CLOCKS_TRIAL_S * 1000000ull;
    if (time_us_64() < due) {
        loop_due(due);
        return;
    }
    settled = true;
    REG_MARKER = 0;
    // The chip itself, not the network: wifi.c has tried to start it several times by now. With it
    // down the board would run on with no way in but the console, also after a power cycle.
    if (setting_is_ours() && !wifi_chip_up())
        give_up(GAVE_UP_WIFI);
    if (!on_trial || !setting_is_ours())
        return;
    const char *why = settings_set(sys_clock, clocks_sys_store(running_mhz, CLOCKS_GOOD));
    on_trial = why != NULL;             // clocks_reboot() tries once more
    if (why)
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "clocks: sys: %u MHz passed its trial, but that isn't "
                "saved: %s", running_mhz, why);
    else
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "clocks: sys: %u MHz passed its trial", running_mhz);
}

void clocks_reboot(void) {
    if (giving_up)
        return;
    REG_MARKER = 0;
    if (on_trial && setting_is_ours())  // asked for: the trial starts over, unless it was passed
        settings_set(sys_clock, clocks_sys_store(running_mhz, settled ? CLOCKS_GOOD : CLOCKS_NEW));
}

unsigned clocks_failed_mhz(void) {
#if CAN_SET_SYS
    uint8_t s = settings()->sys_clock;
    if (running_mhz == CLOCKS_DEFAULT_SYS_MHZ && clocks_sys_proof(s) == CLOCKS_TRIED)
        return clocks_sys_mhz(s);
#endif
    return failed_here;                 // also if that couldn't be saved
}

// --- the command ---------------------------------------------------------------------------------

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

#define NEXT_BOOT "from the next boot"

static uint32_t asked_mhz(uint8_t setting) {
    return setting ? setting * 1000u : CLOCKS_ASKED_DEFAULT;
}

static void show(shell_t *sh) {
    char line[CLOCKS_LINE_MAX];
    uint32_t sys = measured(clk_sys, CLOCKS_FC0_SRC_VALUE_CLK_SYS);
    uint32_t peri = measured(clk_peri, CLOCKS_FC0_SRC_VALUE_CLK_PERI);
    shell_printf(sh, "%s\n", clocks_heading(line, sizeof(line)));
    const sos_config_t *c = settings();
    unsigned asked = clocks_sys_mhz(c->sys_clock);
    char note[48] = "";
    if (clocks_failed_mhz())
        snprintf(note, sizeof(note), "%u MHz failed", asked);
    else if (CAN_SET_SYS && (asked != running_mhz || (asked != CLOCKS_DEFAULT_SYS_MHZ &&
                                      clocks_sys_proof(c->sys_clock) == CLOCKS_NEW)))
        snprintf(note, sizeof(note), "%u MHz at the next boot", asked);
    else if (on_trial)
        snprintf(note, sizeof(note), "on trial");
    put(sh, &(clocks_row_t){.name = "sys", .khz = sys, .limit_khz = CLOCKS_LIMIT_SYS_KHZ,
                            .source = "crystal, system PLL",
                            .asked_khz = !CAN_SET_SYS ? 0 : c->sys_clock ? asked * 1000u
                                                                         : CLOCKS_ASKED_DEFAULT,
                            .note = note[0] ? note : NULL});
    unsigned div = qmi_divider(qmi_hw->m[0].timing);
    row(sh, "flash", clocks_divided(sys, div), CLOCKS_LIMIT_FLASH_KHZ, "sys", div);
#if SOS_BOARD_PLUS2
    if (psram_is_available()) {
        div = qmi_divider(qmi_hw->m[1].timing);
        put(sh, &(clocks_row_t){.name = "psram", .khz = clocks_divided(sys, div),
                                .limit_khz = CLOCKS_LIMIT_PSRAM_KHZ, .source = "sys", .divider = div,
                                .asked_khz = asked_mhz(c->psram_clock),
                                .note = c->psram_clock != used_psram ? NEXT_BOOT : NULL});
    }
#endif
    div = wifi_div * WIFI_CYCLES_PER_BIT;
    put(sh, &(clocks_row_t){.name = "wifi", .khz = board_radio_ok() ? clocks_divided(sys, div) : 0,
                            .limit_khz = CLOCKS_LIMIT_WIFI_KHZ, .source = "sys", .divider = div,
                            .asked_khz = asked_mhz(c->wifi_clock),
                            .note = c->wifi_clock != used_wifi ? NEXT_BOOT : NULL});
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

// `clocks sys`, `clocks psram` and `clocks wifi`: saved, and used from the next boot on.
// False if it wasn't changed, after saying why.
static bool set_sys(shell_t *sh, unsigned mhz) {
    bool passed = running_mhz == mhz && settled && wifi_chip_up();
    uint8_t set = clocks_sys_store(mhz, passed ? CLOCKS_GOOD : CLOCKS_NEW);
    if (shell_change_failed(sh, settings_set(sys_clock, set)))
        return false;
    on_trial = on_trial && running_mhz == mhz && !passed;
    failed_here = 0;
    shell_log_change(sh, "config: sys clock %u MHz%s", mhz, set ? "" : " (default)");
    if (mhz == running_mhz && clocks_sys_proof(set) != CLOCKS_NEW) {
        shell_printf(sh, "sys: %u MHz\n", mhz);
        return true;
    }
    shell_printf(sh, "sys: %u MHz from the next boot ('reboot')\n", mhz);
    if (mhz * 1000u > CLOCKS_LIMIT_SYS_KHZ)
        shell_printf(sh, "warning: over the chip's rated 150 MHz. Its first boot is a trial: if the "
                         "board resets within\n3 minutes, or Wi-Fi doesn't start, it goes back to "
                         "150 MHz until 'clocks sys' is given again\n");
    return true;
}

// why: what settings_set() returned.
static bool set_bus(shell_t *sh, const char *name, const char *why, unsigned mhz) {
    if (shell_change_failed(sh, why))
        return false;
    if (mhz) {
        shell_log_change(sh, "config: %s clock %u MHz", name, mhz);
        shell_printf(sh, "%s: at most %u MHz from the next boot\n", name, mhz);
    } else {
        shell_log_change(sh, "config: %s clock (default)", name);
        shell_printf(sh, "%s: the default from the next boot\n", name);
    }
    return true;
}

static bool whole_mhz(const char *s, unsigned min, unsigned max, unsigned *mhz) {
    unsigned tenths;
    if (!clocks_parse(s, min * 10u, max * 10u, &tenths) || tenths % 10u)
        return false;
    *mhz = tenths / 10u;
    return true;
}

static void set_default(shell_t *sh) {
    const sos_config_t *c = settings();
    if ((c->sys_clock && !set_sys(sh, CLOCKS_DEFAULT_SYS_MHZ)) ||
        (c->psram_clock && !set_bus(sh, "psram", settings_set(psram_clock, 0), 0)) ||
        (c->wifi_clock && !set_bus(sh, "wifi", settings_set(wifi_clock, 0), 0)))
        return;                         // the next would fail alike
#if SOS_HAVE_FILES
    sdcard_clock_set(sh, 0);
#else
    shell_printf(sh, "every clock is at its default from the next boot\n");
#endif
}

void clocks_command(shell_t *sh, char *args) {
    char *name = args ? strtok(args, " ") : NULL;
    char *value = name ? strtok(NULL, " ") : NULL;
    bool more = value && strtok(NULL, " ");
    if (!name) {
        show(sh);
        return;
    }
    bool def = value && !strcmp(value, "default");
    unsigned v = 0;
    if (more) {
        ;
    } else if (!strcmp(name, "default") && !value) {
        if (shell_require_root(sh))
            set_default(sh);
        return;
    } else if (!value) {
        ;
#if CAN_SET_SYS
    } else if (!strcmp(name, "sys")) {
        if (def)
            v = CLOCKS_DEFAULT_SYS_MHZ;
        if (def || (whole_mhz(value, 1, 255, &v) && clocks_sys_store(v, CLOCKS_NEW) !=
                                                    CLOCKS_SYS_NONE)) {
            if (shell_require_root(sh))
                set_sys(sh, v);
            return;
        }
    } else if (!strcmp(name, "psram")) {
        if (def || whole_mhz(value, CONFIG_PSRAM_CLOCK_MIN, CONFIG_PSRAM_CLOCK_MAX, &v)) {
            if (shell_require_root(sh))
                set_bus(sh, name, settings_set(psram_clock, (uint8_t)v), v);
            return;
        }
#endif
    } else if (!strcmp(name, "wifi")) {
        if (def || whole_mhz(value, CONFIG_WIFI_CLOCK_MIN, CONFIG_WIFI_CLOCK_MAX, &v)) {
            if (shell_require_root(sh))
                set_bus(sh, name, settings_set(wifi_clock, (uint8_t)v), v);
            return;
        }
#if SOS_HAVE_FILES
    } else if (!strcmp(name, "sd")) {
        if (def || clocks_parse(value, CONFIG_SD_CLOCK_MIN, CONFIG_SD_CLOCK_MAX, &v)) {
            sdcard_clock_set(sh, v);                            // asks for root itself
            return;
        }
#endif
    }
    shell_eprintf(sh, "usage: clocks [<name> <MHz> | <name> default | default]\n"
#if CAN_SET_SYS
                      "  sys    150, 200 or 218, from the next boot\n"
                      "  psram  %u to %u, from the next boot\n"
#endif
                      "  wifi   %u to %u, from the next boot\n"
#if SOS_HAVE_FILES
                      "  sd     1 to 75, at most one decimal; at once\n"
#endif
                  ,
#if CAN_SET_SYS
                  CONFIG_PSRAM_CLOCK_MIN, CONFIG_PSRAM_CLOCK_MAX,
#endif
                  CONFIG_WIFI_CLOCK_MIN, CONFIG_WIFI_CLOCK_MAX);
    shell_job_failed(sh);
}
