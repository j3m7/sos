// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See otplock.h.

#include "core/otplock.h"

#include "hardware/regs/otp.h"
#include "hardware/regs/powman.h"
#include "hardware/structs/otp.h"
#include "hardware/structs/powman.h"
#ifdef SOS_OTP_BOOTDIS
#include "hardware/powman.h"
#endif

#include "core/log.h"

_Static_assert(sizeof(otp_hw->sw_lock) / sizeof(otp_hw->sw_lock[0]) == OTPLOCK_PAGES,
               "a lock register for each page");

static uint64_t left_open;

void otplock_boot(uint64_t open) {
    left_open = open;
#ifndef SOS_BURN_IMAGE
    // A write is OR'd into what is there, so a page OTP already locks further stays so.
    for (unsigned page = 0; page < OTPLOCK_PAGES; page++)
        if (!(open >> page & 1u))
            otp_hw->sw_lock[page] = OTP_SW_LOCK0_SEC_VALUE_READ_ONLY << OTP_SW_LOCK0_SEC_LSB;
#ifdef SOS_OTP_BOOTDIS
    // After the next reset of OTP, which opens the locks, the boot ROM starts the firmware as
    // usual and takes no boot vector from the scratch registers.
    otp_hw->bootdis = OTP_BOOTDIS_NEXT_BITS;
    powman_set_bits(&powman_hw->bootdis, POWMAN_BOOTDIS_NEXT_BITS);
#endif
#endif
}

bool otplock_ok(unsigned *page) {
#ifndef SOS_BURN_IMAGE
    for (unsigned i = 0; i < OTPLOCK_PAGES; i++)
        if (!(left_open >> i & 1u) && !(otp_hw->sw_lock[i] & OTP_SW_LOCK0_SEC_BITS)) {
            *page = i;
            return false;
        }
#endif
    *page = 0;
    return true;
}

bool otplock_bootdis_ok(void) {
#ifndef SOS_BURN_IMAGE
    return (otp_hw->bootdis & OTP_BOOTDIS_NEXT_BITS) && (powman_hw->bootdis & POWMAN_BOOTDIS_NEXT_BITS);
#else
    return true;
#endif
}

void otplock_report(void) {
    unsigned page;
    if (!otplock_ok(&page))
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR,
                "otp: LOCKING PAGE %u DID NOT TAKE: this firmware could program it", page);
    if (!otplock_bootdis_ok())
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING,
                "otp: BOOTDIS isn't set: a restart could skip the page locks");
}
