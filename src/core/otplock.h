// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The soft locks that keep this firmware from programming OTP: every page is made read-only for
// Secure code at the start of each boot, before anything from outside is read. They are
// registers (SW_LOCKn), not a write to OTP: they hold until OTP is next reset, which every
// restart does, and can be tightened but not loosened. Reads work as before.
//
// All 64, not only the pages SOS uses: a page's lock also guards its own lock word (datasheet
// section 13.5.4), so a stray write can't shut a page for good either. The root secret's page
// goes on to "inaccessible" at the end of boot (core/rootsource.h).
//
// The burn image (SOS_BURN_IMAGE) programs OTP, so it sets none of this.

#ifndef SOS_OTPLOCK_H
#define SOS_OTPLOCK_H

#include <stdbool.h>
#include <stdint.h>

#define OTPLOCK_PAGES 64

// Sets the locks. First thing at boot; logs nothing, as the log hasn't started. `open`: pages left
// as OTP has them, a bit each, for a boot that is to write them (core/keymode_board.h); 0 in every
// other. Called again with 0, it locks those too.
void otplock_boot(uint64_t open);

// Do the registers say that no page can be programmed, but for those left open? If not, *page is the first that can.
// Always true in the burn image, where they are open on purpose.
bool otplock_ok(unsigned *page);

// Will the boot ROM ignore boot vectors after the next reset of OTP (BOOTDIS)? False in a build with
// SOS_OTP_BOOTDIS off. Always true in the burn image.
bool otplock_bootdis_ok(void);

// After log_init(): says in the log if the locks or BOOTDIS aren't set.
void otplock_report(void);

#endif
