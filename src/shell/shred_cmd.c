// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See shred_cmd.h. Any logged-in root, on the console or over SSH, with the console's password.

#include "shell/shred_cmd.h"

#include <stdint.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"

#include "core/board.h"
#include "core/failcount.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/settings.h"
#include "core/shred_board.h"
#include "core/wdog.h"
#include "shell/login.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/updrun.h"
#endif
#if SOS_HAVE_FILES
#include "files/sdcard.h"
#endif

static unsigned console_flags;          // what the console's question was about
static uint64_t ssh_not_before;         // ms

static void refuse(shell_t *sh, const char *why) {
    shell_eprintf(sh, "shred: %s\n", why);
    shell_job_failed(sh);
}

static void list(shell_t *sh, unsigned flags) {
    shred_board_facts_t f;
    shred_board_facts(&f);
    shell_printf(sh, "This destroys, for good:\n"
                     "  settings, passwords, keys, users, the SSH host key and the history\n");
    if (f.secret_page < 0)
        shell_printf(sh, "  the root secret in flash\n");
    else if (!f.secret_stays)
        shell_printf(sh, "  the root secret in OTP page %d\n", f.secret_page);
#if SOS_HAVE_FILES
    sdcard_health_t card;
    sdcard_health_state(&card);
    shell_printf(sh, "  the SD card in the slot%s: %s\n",
                 card.encrypted || card.locked ? ", encrypted" : card.mounted ? ", not encrypted" : ", if there is one",
                 flags & SHRED_FULL ? "every sector overwritten, which takes hours, then erased"
                                    : "erased ('full' also overwrites it, which takes hours)");
#endif
    if (flags & SHRED_LOCK)
        shell_printf(sh, "  THE BOARD ITSELF: it will never start again, with any firmware\n");
    if (f.secret_stays)
        shell_printf(sh, "It can't destroy the root secret in OTP page %d: that page is locked for good.%s\n",
                     f.secret_page, flags & SHRED_LOCK ? " Nothing will run that could read it." : "");
    shell_printf(sh, "Not reached: cards that aren't in the slot, and copies made earlier.\n");
#if SOS_HAVE_FILES
    if (!(flags & SHRED_FULL) && card.mounted && !card.encrypted)
        shell_printf(sh, "WARNING: a card that isn't encrypted may keep old data after an erase: use 'full', or "
                         "destroy the card.\n");
#endif
    if (f.last_page && !(flags & SHRED_LOCK))
        shell_printf(sh, "WARNING: the new root secret takes the last OTP page. If the power goes while it is "
                         "written, the board is locked out for good.\n");
}

// The SSH connection's last lines go out, for at most 2 seconds. What had to go is gone.
static void let_out(void) {
    absolute_time_t until = make_timeout_time_ms(2000);
    while (!time_reached(until)) {
        wdog_feed();
        if (board_radio_ok())
            cyw43_arch_poll();
        sleep_ms(1);
    }
}

static void go(shell_t *sh, unsigned flags) {
    const char *why = shred_board_refused(flags);
#ifdef SOS_UPDATE_INSTALL
    // On trial no store can be written, and a restart would go back to firmware that may not know of this.
    if (!why && updrun_on_trial())
        why = updrun_keep("for a shred");
#endif
    if (why) {
        refuse(sh, why);
        return;
    }
    if (!shred_board_begin(flags)) {
        refuse(sh, "its record couldn't be written: nothing was destroyed");
        return;
    }
    shell_printf(sh, "The settings, the keys and the history are destroyed. The board restarts and goes on by "
                     "itself%s.\nThe rest can be followed on its serial console only.\n",
                 flags & SHRED_LOCK ? ", and doesn't come back" : "");
    let_out();
    shred_board_restart();
}

static void console_right(shell_t *sh) { go(sh, console_flags); }

static const char *ssh_check(char *answer) {
    unsigned n = shred_board_ssh_tries();
    uint64_t now = to_ms_since_boot(get_absolute_time());
    if (n >= SHRED_SSH_TRIES)
        return "too many wrong passwords over SSH: log in at the console first";
    // After a restart the wait starts again.
    uint64_t from = ssh_not_before ? ssh_not_before : failcount_delay_ms(n);
    if (now < from)
        return "too soon after a wrong password: wait half a minute";
    if (settings_console_checking())
        return "the console is checking a password: try again";
    if (!shred_board_ssh_count())       // before the check: cut short it counts
        return "the count of wrong passwords can't be kept";
    int r = settings_console_check_now(answer);
    if (r > 0) {
        shred_board_ssh_clear();
        return NULL;
    }
    if (!r)
        return "the password couldn't be checked now: try again";
    ssh_not_before = to_ms_since_boot(get_absolute_time()) + failcount_delay_ms(n + 1);
    log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING, "shred: wrong console password over SSH (%u of %u)", n + 1,
            SHRED_SSH_TRIES);
    return "wrong password";
}

static void on_password(shell_t *sh, char *answer, void *arg) {
    unsigned flags = (unsigned)(uintptr_t)arg;
    if (!answer) {
        shell_eprintf(sh, "nothing was destroyed\n");
        shell_job_failed(sh);
        return;
    }
    if (shell_is_console(sh)) {
        console_flags = flags;
        login_check_password(sh, answer, console_right);
        return;
    }
    const char *why = ssh_check(answer);
    keyprov_wipe(answer, strlen(answer));
    if (why)
        refuse(sh, why);
    else
        go(sh, flags);
}

void shred_command(shell_t *sh, char *args) {
    unsigned flags = 0;
    bool plan = false, bad = false;
    if (!shell_require_root(sh))
        return;
    for (char *save = NULL, *w = args ? strtok_r(args, " ", &save) : NULL; w; w = strtok_r(NULL, " ", &save)) {
        unsigned f = !strcmp(w, "lock") ? SHRED_LOCK : !strcmp(w, "full") ? SHRED_FULL : 0;
        if (!strcmp(w, "plan") && !plan)
            plan = true;
        else if (f && !(flags & f))
            flags |= f;
        else
            bad = true;
    }
    if (bad) {
        refuse(sh, "usage: shred [plan] [lock] [full]");
        return;
    }
    const char *why = shred_board_refused(flags);
    if (plan) {
        list(sh, flags);
        if (why)
            shell_printf(sh, "It can't be run now: %s.\n", why);
        shell_printf(sh, "Nothing was destroyed.\n");
        return;
    }
    if (!why && !shell_is_console(sh) && shred_board_ssh_tries() >= SHRED_SSH_TRIES)
        why = "too many wrong passwords over SSH: log in at the console first";
    if (why) {
        refuse(sh, why);
        return;
    }
    list(sh, flags);
    shell_printf(sh, "It starts as soon as the password is right, and can't be stopped. Ctrl-C now leaves "
                     "everything as it is.\n");
    shell_ask(sh, "Console password: ", true, on_password, (void *)(uintptr_t)flags);
}
