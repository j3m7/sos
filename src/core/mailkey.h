// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The keys that seal what clients keep on the card: a base key derived from the root secret at boot and kept in RAM,
// combined with the owner secret when a key is asked for (the caller wipes it straight afterwards). So a card read
// elsewhere doesn't give what is sealed, and `config reset`, which erases the owner secret, ends it all. The names
// are from the firmware's mail, which this first served; they are in what is derived, so they stay.

#ifndef SOS_CORE_MAILKEY_H
#define SOS_CORE_MAILKEY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAILKEY_LEN 32

// At boot, before keyprov_lock(): derive the base key.
void mailkey_init(void);

// NULL if keys can be had now, else why not (no root secret; no owner secret stored yet: set the board up and save
// the configuration first).
const char *mailkey_unavailable(void);

// One key of its own for each use. A new use is a line here and its name in mailkey.c; tests/test_mailkey.c checks
// that no two uses have the same key, and that those there are have not changed. A name never changes: what was
// sealed under it would not open.
typedef enum {
    MAILKEY_SSH_USER,                   // the users' own SSH keys (ssh/sshc_keybase.c)
    MAILKEY_SECRETS,                    // the users' secrets for servers (core/secrets.c)
    MAILKEY_USES
} mailkey_use_t;

// False (out zeroed) if there is no key now (mailkey_unavailable()). The caller wipes it.
bool mailkey_derive(mailkey_use_t use, uint8_t out[MAILKEY_LEN]);

#endif
