// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's side of sealing the users' SSH keys (ssh/sshc_key.h), with a key of their own from
// mail/mailkey.h's base and the owner secret.

#ifndef SOS_SSHC_KEYBASE_H
#define SOS_SSHC_KEYBASE_H

#include <stdbool.h>
#include <stdint.h>

#include "ssh/sshc_key.h"

// Make a pair for `uid`, or open the private half of one (the caller wipes `seed`). NULL, or
// what's wrong.
const char *sshc_keybase_make(uint16_t uid, const char *comment, sshc_key_t *k);
const char *sshc_keybase_open(uint16_t uid, const sshc_key_t *k, uint8_t seed[SSHC_KEY_LEN]);

#endif
