// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keymode_board.h.

#include "core/keymode_board.h"

#include <string.h>

#include "hardware/structs/powman.h"
#include "hardware/watchdog.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"

#include "core/bootsel.h"
#include "core/failflash.h"
#include "core/glitchdet.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/rootsource.h"
#include "core/settings.h"
#include "core/wdog.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/updrun.h"
#endif

// POWMAN scratch 7 (glitchdet.c lists who has the others). A power cut clears it.
#define REG_REQUEST (powman_hw->scratch[7])

static keymode_what_t wanted;
static uint32_t result;                 // of the key mode just before this start
static const shell_io_t *console;

void keymode_request(keymode_what_t what) {
    if (!stdio_usb_connected())
        return;
    REG_REQUEST = keymode_pack(what);
    wdog_reboot();
}

void keymode_boot(void) {
    result = REG_REQUEST;
    wanted = keymode_unpack(result);
    REG_REQUEST = 0;
}

void keymode_report(void) {
    unsigned wrong;
    bool serious;
    const char *text = keymode_result_text(result, &wrong, &serious);
    if (text)
        log_msg(SOS_LOG_AUTH | (serious ? SOS_LOG_WARNING : SOS_LOG_NOTICE),
                "key mode, before this start: %s; %u wrong password%s", text, wrong,
                wrong == 1 ? "" : "s");
}

static const keymode_op_t *find_op(keymode_what_t what);

bool keymode_wanted(void) {
#ifdef SOS_UPDATE_INSTALL
    if (updrun_on_trial())
        return false;
#endif
    return find_op(wanted) != NULL;
}

// --- the operations --------------------------------------------------------------------------------

#ifdef SOS_TEST_COMMANDS
static bool try_run(void (*write)(const char *text)) {
    write("This is where it would write. Nothing was written.\n");
    return true;
}

static const keymode_op_t try_op = {
    "a try (test build)",
    "This goes through every step and writes nothing.\n",
    "Type 'yes' to go on: ", "yes", try_run,
};
#endif

static const keymode_op_t *find_op(keymode_what_t what) {
#ifdef SOS_TEST_COMMANDS
    if (what == KEYMODE_TRY)
        return &try_op;
#else
    (void)what;
#endif
    return NULL;
}

// --- the board's side of the loop --------------------------------------------------------------------

static uint64_t now_ms(void) { return time_us_64() / 1000; }

static int read_key(void) {
    char c;
    return console->read(NULL, &c, 1) == 1 ? (unsigned char)c : -1;
}

static void write_text(const char *text) {
    console->write(NULL, text, (int)strlen(text));
}

static bool connected(void) { return stdio_usb_connected(); }

static int check_step(void) {
    int r = settings_console_check_step();
    return r == 0 ? KEYMODE_CHECK_MORE : r == 1 ? KEYMODE_CHECK_RIGHT : KEYMODE_CHECK_WRONG;
}

static const keymode_io_t board_io = {
    now_ms, read_key, write_text, connected, bootsel_held,
    settings_console_has_password, settings_console_check_begin, check_step,
    settings_console_check_abort, failflash_count, failflash_attempt, failflash_clear,
};

// Not wdog_reboot(): the card and Wi-Fi, which that puts away first, were never started.
static void __attribute__((noreturn)) restart(keymode_end_t how) {
    REG_REQUEST = keymode_pack_result(how, keymode_wrong());
    write_text("Restarting.\n");
    sleep_ms(100);                      // for the line to go out
    watchdog_reboot(0, 0, 0);
    for (;;)
        tight_loop_contents();
}

void keymode_run(const shell_io_t *io) {
    console = io;
    const keymode_op_t *op = find_op(wanted);
    if (!op)                            // never: keymode_wanted() was asked first
        restart(KEYMODE_STOPPED);
    REG_REQUEST = keymode_pack_result(KEYMODE_RUNNING, 0);     // until it ends in order
    keyprov_lock();                     // no more keys: the root secret's page is closed
    // A password that can't be checked must not count as none set (shell.c, console_no_keys()).
    if (!rootsource_ok() || settings_console_password_unknown()) {
        write_text("\nKey mode: the console's password can't be checked on this board.\n");
        restart(KEYMODE_STOPPED);
    }
    keymode_start(op, &board_io);
    keymode_end_t end;
    while ((end = keymode_step()) == KEYMODE_RUNNING) {
        wdog_feed();
        REG_REQUEST = keymode_pack_result(KEYMODE_RUNNING, keymode_wrong());    // if cut short now
        glitchdet_poll();               // how long this run was up, for the history
        if (!settings_console_checking())
            sleep_ms(2);
    }
    restart(end);
}
