// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The feature record (core/featrec.h) in this board's flash: settings of single features, sealed
// under a key made from the root secret and the owner secret. `config reset` erases it, and what
// an erase missed can't be opened by the next owner.
//
// Main loop only.

#ifndef SOS_FEATSTORE_H
#define SOS_FEATSTORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/featrec.h"

// At boot, before keyprov_lock().
void featstore_init(void);

// NULL if a record can be opened and saved now, else why not.
const char *featstore_unavailable(void);

// Show fn the list as saved last (empty if nothing is), to take its fields from with
// featrec_get(). NULL, or why it can't be read; fn isn't called then. *lost (may be NULL): the
// record is there and will never open, another owner's or damaged, so a save starts a new one.
typedef void (*featstore_read_fn)(const uint8_t *list, size_t len, void *arg);
const char *featstore_read(featstore_read_fn fn, void *arg, bool *lost);

// Load the list, let fn change its own fields with featrec_put() (false: they don't fit), and
// save it: the other features' fields stay. A list that can't be read now (no memory) is never
// saved over; one that is lost is. NULL, or why nothing changed.
typedef bool (*featstore_change_fn)(uint8_t *list, size_t *len, size_t cap, void *arg);
const char *featstore_change(featstore_change_fn fn, void *arg);

// Erase it: `config reset`.
void featstore_erase(void);

#endif
