// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_HOSTKEY_H
#define SOS_HOSTKEY_H

#include <stdbool.h>
#include <stdint.h>

// At boot, once.
void hostkey_init(void);

// The device's SSH host key (Ed25519, DER), from the settings' identity, making and storing one if
// this board's owner has none yet. It never leaves the device. It stays where it is, unchanged,
// until `config reset` wipes it.
//
// False if there is no host key. On a board that isn't set up yet that is the normal state:
// call again once it is (cheap while nothing changed). Any other failure is final until the
// next reboot. The first call should come before Wi-Fi starts, when a flash write is simplest.
bool hostkey_get(const uint8_t **der, uint32_t *len);

// The owner secret and the host key were just destroyed (`config reset`): the next hostkey_get()
// decides afresh. The SSH server must be stopped: it holds a pointer to the key.
void hostkey_owner_gone(void);

// An image on trial (core/updrun.h) makes none, as it can't store one. Once it is confirmed: the
// next hostkey_get() may.
void hostkey_after_trial(void);

// For the `hostkey` health check (core/statecheck.h). What is stored is the `config` check's.
typedef struct {
    bool have_key;              // a host key is in use
    bool gave_up;               // none, for a reason that lasts until a reboot (or a refusal)
} hostkey_health_t;
void hostkey_health(hostkey_health_t *out);

#endif
