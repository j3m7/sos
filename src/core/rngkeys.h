// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The master DRBG (core/rngmaster.h) and the health checks (core/health.h) together (#936): the
// reseed before every key, and the hourly reseed's step in the main loop. Pure C over the two,
// so tests/test_rngkeys.c runs them with a fake trng check. health_keys_ready() is declared in
// core/health.h, where its callers look.

#ifndef SOS_RNGKEYS_H
#define SOS_RNGKEYS_H

#include "core/rngmaster.h"

// The main loop's step, once per pass after health_poll(): rngmaster_poll(), then the trng check
// at once (health_run_now()) when
//   - the hourly reseed failed for the RNGMASTER_FAILS_CHECK-th time in a row: the check owns the
//     KEYS gate, so its FAIL shuts it;
//   - a reseed worked while the check is FAIL: a FAIL that a failed reseed set (or a passing
//     TRNG the check misjudged once) is judged again, rather than holding KEYS shut until a run
//     by hand. A TRNG that really fails fails again.
// While the master is lost (rngmaster_lost()), trng instead shows it as FAIL ("master DRBG lost:
// no random numbers"), kept until the master is made again: `health` shows it, not only dmesg,
// and KEYS is shut. health_keys_ready() does the same when a key's reseed loses it.
// Returns what rngmaster_poll() did.
rngmaster_poll_t rngkeys_poll(void);

#endif
