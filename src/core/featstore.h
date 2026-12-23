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

// The list as saved last (featrec_load()). The caller wipes it.
featrec_status_t featstore_load(uint8_t *list, size_t cap, size_t *len);

// Save the list. NULL, or why it wasn't.
const char *featstore_save(const uint8_t *list, size_t len);

// Erase it: `config reset`.
void featstore_erase(void);

#endif
