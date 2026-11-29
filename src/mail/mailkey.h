// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's side of sealing mail passwords (mail/mailseal.h): the mail seal base key, derived
// from the root secret at boot and kept in RAM, combined with the owner secret when a password
// is sealed or opened. The account key is wiped straight afterwards.

#ifndef SOS_MAIL_MAILKEY_H
#define SOS_MAIL_MAILKEY_H

#include <stdbool.h>
#include <stddef.h>

#include "mail/account.h"

// At boot, before keyprov_lock(): derive the base key.
void mailkey_init(void);

// NULL if passwords can be sealed and opened now, else why not (no root secret; no owner secret
// stored yet: set the board up and save the configuration first).
const char *mailkey_unavailable(void);

// Seal pw (n bytes) into a (mailseal_seal()). NULL, or what's wrong.
const char *mailkey_seal(mail_account_t *a, const char *pw, size_t n);

// Open a's password into out (mailseal_open()). NULL, or what's wrong. The caller wipes out.
const char *mailkey_open(const mail_account_t *a, char *out, size_t cap);

#endif
