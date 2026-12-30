// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The running image's trial on the board (docs/design/ota.md §6, §7), after `update install` or
// `update back` started it: whether there is one, keeping the image or giving it up, and what is
// kept in flash beside the slots. When to do which is core/updtrial.h's.

#ifndef SOS_UPDRUN_H
#define SOS_UPDRUN_H

#include <stdbool.h>
#include <stdint.h>

#include "core/slot.h"
#include "core/updtrial.h"

// Beside the slots, a sector each (core/slots_16mb.h, slots_4mb.h): UPDRUN_FIRST_OFFSET, the other
// slot's first sector, as it was when the running image was confirmed; UPDRUN_FLAG_OFFSET, the sector
// with its trial flag, while `update back` rewrites it; UPDRUN_RECORD_OFFSET, the record.

// At boot, once the reset's reason is known and before any store is read: on trial, the stores are
// held (core/flashop.h). Logs an update that was undone.
void updrun_boot(void);
// From the main loop: keeps the image, or gives it up, when it is time.
void updrun_poll(void);

bool updrun_on_trial(void);
// Confirming it left its flash sector wrong: still on trial, and a restart might find no image.
bool updrun_damaged(void);
// Why a restart someone asks for (`reboot`, `update back`) is refused: it is damaged. NULL if it isn't.
const char *updrun_no_restart(void);
// On trial: the seconds until it is given up, and what it waits for (NULL: only for time).
unsigned updrun_time_left_s(const char **waits_for);

// Confirms the running image, and does what was held back. NULL, or why it couldn't: it is still on
// trial then. Holds the main loop for a few hundred milliseconds. `how`: for the log.
const char *updrun_keep(const char *how);
// Ends the trial: back to the older image, by a restart. Doesn't return.
void updrun_give_up(const char *why) __attribute__((noreturn));

// Writes the record and restarts into the image in `slot`, on trial. Returns only if the
// record couldn't be written or the boot ROM refused.
void updrun_start(slot_id_t slot, const char *version);
// Before a slot is written: what is kept of the image in it is worth nothing any more.
bool updrun_forget_kept(void);

bool updrun_record(updtrial_record_t *r);

#endif
