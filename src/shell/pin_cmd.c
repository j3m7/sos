// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pin` (see pin_cmd.h, man/pin.txt).

#include "shell/pin_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/pins.h"

#define WATCH_DEBOUNCE_MS 20    // a new level counts once it has held this long
#define WATCH_STALE_MS 5000     // a watch not stepped for this long is in a stopped job (Ctrl-Z)

static const pin_hw_t *hw;
// Pins the command set up (shown as "set by pin"; `sd detect` leaves them alone), and of those
// the ones the console's shell set: only those go back to input, no pull, when the console locks
// (pin_release_all). A pin root set over SSH stays as set: the console's lock says nothing about
// the SSH session that drives it, and a console that locks itself on an idle timer must not
// switch off what a remote root session is running (users.md §8.1).
static uint64_t changed, by_console;

static struct {
    const shell_t *owner;       // the shell that watches, from its start to its end: NULL if none
    unsigned pin;
    bool level;                 // the level last reported
    bool seen;                  // a different level, and since when
    uint64_t seen_at, last_at;
    uint64_t stepped_at;        // when its step last ran: a stopped job's does not
} watch;

void pin_hw_set(const pin_hw_t *h) {
    watch.owner = NULL;                 // the pins are another set of pins: no watch of the last
    hw = h;
}

uint64_t pin_changed_mask(void) {
    return changed;
}

// A pin a feature has claimed since (`sd detect <gpio>` refuses one `pin` changed, but a claim
// can come another way) is the feature's now: left as it set it up (#560).
void pin_release_all(void) {
    for (unsigned p = 0; hw && p < hw->count && p < 64; p++)
        if ((by_console & (1ull << p)) && !pins_owner(p))
            hw->set_input(p, PIN_PULL_NONE);
    changed &= ~by_console;
    by_console = 0;
}

static const char *func_name(unsigned f) {
    static const char *const names[] = {"hstx", "spi", "uart", "i2c", "pwm", "sio", "pio0",
                                        "pio1", "pio2", "gpck", "usb", "uart"};
    if (f == PIN_FUNC_NULL)
        return "-";
    return f < sizeof(names) / sizeof(names[0]) ? names[f] : "?";
}

// RP2350-E9 (dev-1's A2 chip): a pad held only by the internal pull-down can stay high after it
// was driven high (src/time/rtc.c). Such a 1 isn't trustworthy. Only a plain input (SIO, output
// off): a peripheral's pin may be driven by it (the UART's TX idles high; found on dev-1).
static bool e9_suspect(const pin_state_t *st) {
    return st->func == PIN_FUNC_SIO && st->input && st->level && st->pull_down && !st->pull_up &&
           !st->out;
}

static void print_header(shell_t *sh) {
    shell_printf(sh, "pin   func dir pull level owner\n");
}

// One pin: "GP15  sio  in  up   1     set by pin". True if its 1 is an E9 suspect.
static bool print_pin(shell_t *sh, unsigned p) {
    pin_state_t st;
    hw->read(p, &st);
    const char *dir = st.func != PIN_FUNC_SIO ? "-" : st.out ? "out" : "in";
    const char *pull = st.pull_up && st.pull_down ? "both" : st.pull_up ? "up"
                     : st.pull_down ? "down" : "none";
    char level = st.out && st.func == PIN_FUNC_SIO && !st.input ? (st.out_level ? '1' : '0')
               : st.input ? (st.level ? '1' : '0') : '-';
    const char *owner = pins_owner(p);
    bool e9 = e9_suspect(&st);
    char name[8];
    snprintf(name, sizeof(name), "GP%u", p);
    shell_printf(sh, "%-5s %-4s %-3s %-4s %c%s    %s\n", name, func_name(st.func), dir, pull, level,
                 e9 ? "*" : " ", owner ? owner : changed & (1ull << p) ? "set by pin" : "");
    return e9;
}

static void e9_note(shell_t *sh) {
    shell_printf(sh, "* only the internal pull-down holds this pin, and on the RP2350 (erratum "
                     "E9) such a pin\n  can read 1 after it was driven high: an external "
                     "pull-down (about 10k) makes the 1 trustworthy\n");
}

// "15", "GP15" or "gp15"; false if it isn't a pin of this chip.
static bool parse_pin(const char *s, unsigned *out) {
    if ((s[0] == 'G' || s[0] == 'g') && (s[1] == 'P' || s[1] == 'p'))
        s += 2;
    if (*s < '0' || *s > '9')
        return false;
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (*end || v >= hw->count)
        return false;
    *out = (unsigned)v;
    return true;
}

// --- watch ---------------------------------------------------------------------------------------

static bool watch_step(shell_t *sh, void *arg, bool cancel);

// The shell that has the watch, or NULL. Kept in the watch itself, from its start to the end of
// its step, so a watch inside a pipeline (`pin 5 watch | grep GP`, whose job is the line's) or in
// a stopped or background job counts too; shell_job_is() sees none of those. A shell that is gone
// from the shells' list without its step hearing a cancel does not keep it. The watch is one
// struct, so two watchers would overwrite each other's pin and level.
static const shell_t *watcher(void) {
    for (unsigned i = 0; watch.owner && i < SHELL_MAX_SHELLS; i++) {
        const shell_t *other = shell_nth(i);
        if (!other)
            break;
        if (other == watch.owner)
            return other;
    }
    watch.owner = NULL;
    return NULL;
}

static bool watch_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        if (watch.owner == sh)
            watch.owner = NULL;
        return false;
    }
    // Another session took the watch while this one's job was stopped (watch_start()): the watch
    // is that session's now, pin and level.
    if (watch.owner != sh) {
        shell_eprintf(sh, "pin: watch ended: another session took the watch while this one was "
                          "stopped\n");
        shell_job_failed(sh);
        return false;
    }
    // Nobody sees a detached shell, and Ctrl-C cannot reach it: the watch ends with the
    // connection, so one root session cannot keep `pin watch` from the others for ever.
    if (sh->io && sh->io->detached) {
        shell_printf(sh, "GP%u: watch ended: the session detached\n", watch.pin);
        watch.owner = NULL;
        return false;
    }
    pin_state_t st;
    hw->read(watch.pin, &st);
    uint64_t now = hw->now_ms();
    watch.stepped_at = now;
    if (st.level == watch.level) {
        watch.seen = false;                 // back before it held: a bounce
        return true;
    }
    if (!watch.seen) {
        watch.seen = true;
        watch.seen_at = now;
        return true;
    }
    if (now - watch.seen_at < WATCH_DEBOUNCE_MS)
        return true;
    watch.level = st.level;
    watch.seen = false;
    shell_printf(sh, "GP%u: %d (+%llu ms)%s\n", watch.pin, st.level ? 1 : 0,
                 (unsigned long long)(watch.seen_at - watch.last_at), e9_suspect(&st) ? " *" : "");
    watch.last_at = watch.seen_at;
    return true;
}

static void watch_start(shell_t *sh, unsigned p) {
    const shell_t *held = watcher();
    // A watch in a job stopped with Ctrl-Z is not stepped, so it hears neither a Ctrl-C nor its
    // session detaching, and no other session can end it: another root shell takes the watch,
    // and the stopped one ends when it is continued (watch_step()). The shell's own stopped watch
    // is its own to continue ('fg').
    if (held && held != sh && hw->now_ms() - watch.stepped_at >= WATCH_STALE_MS)
        held = NULL;
    if (held) {
        char who[SHELL_USER_MAX + 8];
        shell_who(held, who, sizeof(who));
        shell_eprintf(sh, "pin: busy: %s is watching GP%u: try again when it stops (Ctrl-C there, "
                          "or kill its job)\n", who, watch.pin);
        shell_job_failed(sh);
        return;
    }
    pin_state_t st;
    hw->read(p, &st);
    if (!st.input) {
        shell_eprintf(sh, "pin: GP%u's input is off: 'pin %u in' first\n", p, p);
        shell_job_failed(sh);
        return;
    }
    watch.owner = sh;
    watch.pin = p;
    watch.level = st.level;
    watch.seen = false;
    watch.last_at = watch.stepped_at = hw->now_ms();
    shell_printf(sh, "GP%u: %d (Ctrl-C stops)%s\n", p, st.level ? 1 : 0,
                 e9_suspect(&st) ? " *" : "");
    if (e9_suspect(&st))
        e9_note(sh);
    shell_run_job(sh, watch_step, NULL);
}

// --- the command ---------------------------------------------------------------------------------

#define USAGE "usage: pin [<n> [in [up|down|none] | out 0|1 | toggle | watch]]\n"

void pin_command(shell_t *sh, char *args) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "pin");
        return;
    }
    if (!hw || !hw->count) {
        shell_eprintf(sh, "pin: no pins on this build\n");
        shell_job_failed(sh);
        return;
    }
    char *w[5] = {0};
    int n = 0;
    for (char *t = args ? strtok(args, " \t") : NULL; t; t = strtok(NULL, " \t")) {
        if (n == 4) {
            shell_eprintf(sh, USAGE);
            shell_job_failed(sh);
            return;
        }
        w[n++] = t;
    }
    if (n == 0) {
        print_header(sh);
        bool e9 = false;
        for (unsigned p = 0; p < hw->count; p++)
            e9 |= print_pin(sh, p);
        if (e9)
            e9_note(sh);
        return;
    }
    unsigned p;
    if (!parse_pin(w[0], &p)) {
        shell_eprintf(sh, "pin: no pin '%s': this board has GP0-GP%u\n", w[0], hw->count - 1);
        shell_job_failed(sh);
        return;
    }
    if (n == 1) {
        print_header(sh);
        if (print_pin(sh, p))
            e9_note(sh);
        return;
    }
    const char *verb = w[1];
    if (!strcmp(verb, "watch") && n == 2) {
        watch_start(sh, p);
        return;
    }
    bool in = !strcmp(verb, "in") && n <= 3;
    bool out = !strcmp(verb, "out") && n == 3;
    bool toggle = !strcmp(verb, "toggle") && n == 2;
    pin_pull_t pull = PIN_PULL_NONE;
    bool level = false;
    if (in && n == 3) {
        if (!strcmp(w[2], "up"))
            pull = PIN_PULL_UP;
        else if (!strcmp(w[2], "down"))
            pull = PIN_PULL_DOWN;
        else if (strcmp(w[2], "none"))
            in = false;
    }
    if (out) {
        if (!strcmp(w[2], "1"))
            level = true;
        else if (strcmp(w[2], "0"))
            out = false;
    }
    if (!in && !out && !toggle) {
        shell_eprintf(sh, USAGE);
        shell_job_failed(sh);
        return;
    }
    const char *owner = pins_owner(p);
    if (owner) {
        shell_eprintf(sh, "pin: GP%u belongs to %s: not changed\n", p, owner);
        shell_job_failed(sh);
        return;
    }
    if (toggle) {
        pin_state_t st;
        hw->read(p, &st);
        if (st.func != PIN_FUNC_SIO || !st.out) {
            shell_eprintf(sh, "pin: GP%u isn't an output: 'pin %u out 0|1' first\n", p, p);
            shell_job_failed(sh);
            return;
        }
        out = true;
        level = !st.out_level;
    }
    if (out)
        shell_log_change(sh, "pin: GP%u set as output, level %u%s", p, level ? 1u : 0u,
                         toggle ? " (toggled)" : "");
    else
        shell_log_change(sh, "pin: GP%u set as input, pull %s", p,
                         pull == PIN_PULL_UP ? "up" : pull == PIN_PULL_DOWN ? "down" : "none");
    if (out)
        hw->set_output(p, level);
    else
        hw->set_input(p, pull);
    changed |= 1ull << p;
    if (shell_is_console(sh))
        by_console |= 1ull << p;
    else
        by_console &= ~(1ull << p);         // the last to set a pin decides who gives it back
    print_header(sh);
    if (print_pin(sh, p))
        e9_note(sh);
}
