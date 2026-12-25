// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/net_change.h"

#include <stdio.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "net/fw_in.h"
#include "ssh/sshd.h"

void net_change_failed(shell_t *sh, const char *command, const char *why) {
    shell_eprintf(sh, "%s: %s\n", command, why);
    shell_job_failed(sh);
}

bool net_change_who(shell_t *sh, const char *command, net_who_t *w) {
    *w = (net_who_t){.console = shell_is_console(sh)};
    if (shell_output_piped(sh)) {
        net_change_failed(sh, command, "type a change at the prompt: not in a script, a pipe or 'watch'");
        return false;
    }
    if (w->console)
        return true;
    uint32_t at;
    if (sshd_client(sh, &w->from, &at, &w->since_us)) {
        cyw43_arch_lwip_begin();
        w->interface = (uint8_t)fw_in_interface(at);
        cyw43_arch_lwip_end();
        if (w->interface < FW_INTERFACES)
            return true;
    }
    net_change_failed(sh, command, "only from an SSH session or on the console");
    return false;
}

static const char *owner(void) {
    return net_trial() == NET_TRIAL_ROUTE ? "route" : "fw";
}

void net_change_trial(shell_t *sh) {
    uint64_t left = net_trial() ? net_trial_left(net_trial(), time_us_64()) : 0;
    if (left)
        shell_printf(sh, "On trial: the last change goes back in %u s, unless '%s keep' is typed in a new "
                         "session\nor on the console.\n", (unsigned)((left + 999999) / 1000000), owner());
}

void net_change_busy(shell_t *sh, const char *command) {
    char why[80];
    snprintf(why, sizeof(why), "the last change is still on trial: '%s keep' it first, or wait", owner());
    net_change_failed(sh, command, why);
    net_change_trial(sh);
}

bool net_change_words(char *out, size_t cap, int argc, char **argv, int from) {
    size_t n = 0;
    for (int i = from; i < argc; i++) {
        int k = snprintf(out + n, cap - n, "%s%s", i > from ? " " : "", argv[i]);
        if (k < 0 || (size_t)k >= cap - n)
            return false;
        n += (size_t)k;
    }
    return n;
}
