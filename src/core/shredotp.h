// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `shred` and the root secret in one-time-programmable (OTP) memory (docs/security/shred.md §5). OTP bits
// can't be cleared, but they can all be set. EVERY WRITE HERE IS PERMANENT, and destroys.
//
// A page is overwritten marker first: from then on nothing takes it for a root secret, so a start
// after a power cut never reads half-written rows through the guarded alias, which would fault.
//
// No hardware in this file: unit tested on the host with core/rootburn.c's model of OTP.

#ifndef SOS_SHREDOTP_H
#define SOS_SHREDOTP_H

#include <stdbool.h>

#include "core/rootburn.h"

// The lock byte of a page that was overwritten: ROOTBURN_LOCK_BYTE, and read-only for Secure code.
#define SHREDOTP_LOCK_BYTE 0x3du

typedef struct {
    unsigned shredded;          // pages that are overwritten now, a bit each (0 is page 4)
    unsigned kept;              // pages that hold something and can't be written, as their lock says
    unsigned failed;            // pages where a write didn't take, or that can't be read
    bool secret_left;           // a complete secret is still there, or it can't be told
} shredotp_report_t;

// Overwrite every page of the root secret's list that holds something. Can be run again, and goes on
// where it was cut short. A failed row doesn't stop it: the others are overwritten all the same.
// Only ops's readers, write_raw, write_lock1 and tick are used.
void shredotp_run(const rootburn_ops_t *ops, shredotp_report_t *report);

// May this write be made? Only ones that set all of a row that holds something of a secret, and the
// lock words of the list's pages. `lock1_row0`: the row of page 0's PAGEn_LOCK1.
bool shredotp_allowed(unsigned row, unsigned bits, unsigned lock1_row0);

#endif
