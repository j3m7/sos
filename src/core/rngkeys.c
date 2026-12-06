// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The master DRBG and the health checks together: see rngkeys.h.

#include "core/rngkeys.h"

#include <string.h>

#include "core/health.h"

// The master is lost (wolfCrypt gave it up and neither source could make it again): no random
// numbers at all. Shown as trng's FAIL, so `health` (and smoke) shows it, not only dmesg, and the
// KEYS gate is shut by the check that owns it; rngkeys_poll() runs trng again once it is made.
#define LOST_TEXT "master DRBG lost: no random numbers (see dmesg)"

static void show_lost(void) {
    const health_entry_t *e = health_entry((unsigned)health_find("trng"));
    if (e && !(e->result.status == HEALTH_FAIL && !strcmp(e->result.text, LOST_TEXT)))
        health_inject("trng", HEALTH_FAIL, LOST_TEXT);
}

const char *health_keys_ready(uint32_t gates) {
    const char *held = health_gate(gates);
    if (held)
        return held;
    if (rngmaster_reseed())
        return NULL;
    if (rngmaster_lost()) {
        show_lost();
        return "trng";
    }
    // The reseed failed: test the TRNG now, and if it passes, try once more. A reseed failing
    // even then is the TRNG's failure all the same: recorded as the check's, so the gate stays
    // shut and a caller that asks again once the gate is open (hostkey.c) doesn't ask on every
    // pass of the main loop. rngkeys_poll() judges it again after a reseed that works.
    const char *not_run = health_run_now("trng");
    if (!not_run) {
        held = health_gate(gates);
        if (held)
            return held;                // the check failed: its FAIL shuts the gate
        if (rngmaster_reseed())
            return NULL;
        health_inject("trng", HEALTH_FAIL, "passed; reseeding the master DRBG from it failed");
    } else {
        // A job holds the checks (`health run`, `health full`): no verdict on the TRNG now, but
        // the reseed failed, so no key; the same FAIL keeps the gate shut until judged again.
        health_inject("trng", HEALTH_FAIL, "reseeding the master DRBG failed; not run (busy)");
    }
    held = health_gate(gates);
    return held ? held : "trng";
}

rngmaster_poll_t rngkeys_poll(void) {
    rngmaster_poll_t r = rngmaster_poll();
    if (rngmaster_lost()) {             // lost here or in a draw: shown, and kept while lost (a
        show_lost();                    // trng run would only pass over it)
        return r;
    }
    if (r == RNGMASTER_CHECK_TRNG || (r == RNGMASTER_RESEEDED && health_failing("trng")))
        health_run_now("trng");
    return r;
}
