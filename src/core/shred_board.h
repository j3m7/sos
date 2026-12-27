// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `shred` on this board (core/shredrun.h has the steps, docs/security/shred.md the why). THIS DESTROYS
// EVERYTHING THE BOARD KEEPS, and with SHRED_LOCK the board.

#ifndef SOS_SHRED_BOARD_H
#define SOS_SHRED_BOARD_H

#include <stdbool.h>
#include <stdint.h>

#include "core/shredrec.h"
#include "shell/shell.h"

// --- at every start, in this order (main.c) ---------------------------------------------------------

// Before OTP is locked: is there something that looks like a record?
void shred_board_early(void);
// Until shred_board_decide(): there is. Nothing may write the history meanwhile.
bool shred_board_pending(void);
// The OTP pages to leave open for it, a bit each; 0 if none is pending.
uint64_t shred_board_pages(void);
// Before the heap and the PSRAM pool are set up: what the run before left there. A record that
// turns out not to count has done no harm by it.
void shred_board_memory(void);
// Once the root secret's source is known: does the record count? If not it is erased, and the pages
// are closed. In every start: the key for a record of this run's.
bool shred_board_decide(void);
// Do all of it. Ends in a restart, or with the board.
void shred_board_finish(const shell_io_t *console) __attribute__((noreturn));

// What the last one did, in the log, until the board has a console password.
void shred_board_report(void);

// --- the command ------------------------------------------------------------------------------------------

// Why it can't be run as things are, or NULL.
const char *shred_board_refused(unsigned flags);

typedef struct {
    int secret_page;                    // the OTP page with the root secret, or -1: it is in flash
    bool secret_stays;                  // that page can't be written, for good
    bool last_page;                     // the new root secret takes the last page there is
} shred_board_facts_t;
void shred_board_facts(shred_board_facts_t *f);

// What goes at once. False, with nothing done, if the record couldn't be written. The caller then says
// so and calls shred_board_restart().
bool shred_board_begin(unsigned flags);
void shred_board_restart(void) __attribute__((noreturn));

// Wrong passwords given over SSH since the last login at the console with the right one. Kept across
// restarts, and apart from the console's own count, which nobody far away may add to.
#define SHRED_SSH_TRIES 5u
unsigned shred_board_ssh_tries(void);
bool shred_board_ssh_count(void);       // one more, before it is checked. False: it couldn't be kept
void shred_board_ssh_clear(void);

#endif
