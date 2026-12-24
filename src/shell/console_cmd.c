// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `console`: whether the console is on the UART's pins too (see console_uart.h).

#include <string.h>

#include "core/featrec.h"
#include "core/featstore.h"
#include "core/logger.h"
#include "core/settings.h"
#include "shell/console_uart.h"

static bool saved_on;                   // what the record says
static bool known;                      // false: the record couldn't be read

static void take_setting(const uint8_t *list, size_t len, void *arg) {
    (void)arg;
    size_t n;
    const uint8_t *v = featrec_get(list, len, FEATREC_CONSOLE_UART, &n);
    saved_on = v && n == 1 && v[0] == 1;
}

static bool put_setting(uint8_t *list, size_t *len, size_t cap, void *arg) {
    static const uint8_t one = 1;
    return featrec_put(list, len, cap, FEATREC_CONSOLE_UART, &one, *(const bool *)arg ? 1 : 0);
}

// `config reset` erased the record. The port stays on until the next boot: it may be the one the
// reset was typed on, and `setup` comes next.
static void owner_gone(void) {
    saved_on = false;
    known = true;
}

void console_uart_boot(void) {
    settings_on_owner_gone(owner_gone);
    bool lost;
    const char *why = featstore_read(take_setting, NULL, &lost);
    known = !why || lost;               // a lost record says nothing: off
    if (why) {
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "console: can't tell if the UART is on: %s", why);
        return;
    }
    if (!saved_on)
        return;
    console_uart_start();
    log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "console: on the UART too");
}

void console_help(shell_t *sh) {
    shell_printf(sh, "console           the ports the console is on\n");
    if (shell_is_root(sh))
        shell_printf(sh, "console uart on|off  the console on the UART pins (GP0, GP1) too\n");
}

static void status(shell_t *sh) {
    shell_printf(sh, "usb:  on\n");
    bool on = console_uart_running();
    shell_printf(sh, "uart: %s%s\n", on ? "on, GP0 TX, GP1 RX, 115200 baud" : "off",
                 !known            ? " (the setting can't be read: dmesg says why)"
                 : on && !saved_on ? "; off from the next boot"
                                   : "");
}

// Saved first: if that fails, nothing changes.
static void set_uart(shell_t *sh, bool on) {
    if (!known || on != saved_on) {     // as saved: flash isn't written for nothing
        const char *why = featstore_change(put_setting, &on);
        if (why) {
            shell_eprintf(sh, "console: not saved: %s\n", why);
            shell_job_failed(sh);
            return;
        }
        saved_on = on;
        known = true;
        shell_log_change(sh, "console: uart %s", on ? "on" : "off");
    }
    if (on)
        console_uart_start();
    shell_eprintf(sh, "console: uart %s\n", on ? "on" : "off");
    if (!on)
        console_uart_stop();            // after the answer: it may have been asked for there
}

static void console_command(shell_t *sh, int argc, char **argv) {
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "uart"))) {
        status(sh);
        return;
    }
    bool on = argc == 3 && !strcmp(argv[2], "on");
    if (argc != 3 || strcmp(argv[1], "uart") || (!on && strcmp(argv[2], "off"))) {
        shell_eprintf(sh, "usage: console [uart on | uart off]  (man console)\n");
        shell_job_failed(sh);
        return;
    }
    if (shell_require_root(sh))
        set_uart(sh, on);
}

static const shell_word_t uart_words[] = {
    {"on", NULL, SHELL_ROOT}, {"off", NULL, SHELL_ROOT}, {NULL, NULL, 0},
};
static const shell_word_t console_words[] = {
    {"uart", uart_words, 0}, {NULL, NULL, 0},
};
const shell_cmd_t console_commands[] = {
    {"console", NULL, console_command, console_words, 0},
    {0},
};
