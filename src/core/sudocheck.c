// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See sudocheck.h.

#include "core/sudocheck.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "pico/stdlib.h"

#include "core/failcount.h"
#include "core/failflash.h"
#include "core/settings.h"

static settings_check_t *check;         // the one under way
static uint64_t last_wrong_us;          // 0: none since the board started, whose start counts then
static uint32_t went_off;               // how often SUDOCHECK_TRIES was reached since then

static void was_wrong(void) {
    last_wrong_us = time_us_64();
    went_off += failflash_sudo_count() >= SUDOCHECK_TRIES;
}

uint64_t sudocheck_stamp(void) { return settings_console_password_id() + went_off; }

const char *sudocheck_off(void) {
    if (!settings_console_has_password())
        return settings_console_password_unknown() ? "the console password can't be checked now"
                                                   : "no console password is set";
    if (!failflash_usable())
        return "the count of wrong passwords can't be kept";
    // One under way is counted already, but may be right.
    if (failflash_sudo_count() >= SUDOCHECK_TRIES + (check ? 1 : 0))
        return "off after too many wrong passwords, until someone logs in at the console";
    return NULL;
}

const char *sudocheck_refused(char why[SUDOCHECK_WHY_MAX]) {
    const char *off = sudocheck_off();
    if (off)
        return off;
    if (check)
        return "another session's password is being checked: try again";
    uint64_t until = last_wrong_us + failcount_delay_ms(failflash_sudo_count()) * 1000ull, now = time_us_64();
    if (now < until) {
        snprintf(why, SUDOCHECK_WHY_MAX, "too soon after a wrong password: try again in %u s",
                 (unsigned)((until - now + 999999) / 1000000));
        return why;
    }
    return NULL;
}

const char *sudocheck_begin(const char *answer, char why[SUDOCHECK_WHY_MAX]) {
    const char *no = sudocheck_refused(why);
    if (no)
        return no;
    settings_check_t *c = settings_check_new(answer);
    if (!c)
        return "the password couldn't be checked now: try again";
    if (!failflash_sudo_attempt()) {    // counted before it is known: cut short it stays so
        settings_check_free(c);
        was_wrong();
        return "the count of wrong passwords can't be kept";
    }
    check = c;
    return NULL;
}

int sudocheck_step(void) {
    if (!check)
        return -1;
    int r = settings_check_step(check);
    if (!r)
        return 0;
    settings_check_free(check);
    check = NULL;
    if (r > 0)
        failflash_sudo_clear();
    else
        was_wrong();
    return r;
}

void sudocheck_abort(void) {
    if (!check)
        return;
    settings_check_free(check);
    check = NULL;
    was_wrong();
}
