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
#include "mail/mailseal.h"

// At boot, before keyprov_lock(): derive the base key.
void mailkey_init(void);

// NULL if passwords can be sealed and opened now, else why not (no root secret; no owner secret
// stored yet: set the board up and save the configuration first).
const char *mailkey_unavailable(void);

// Seal pw (n bytes) into a (mailseal_seal()). NULL, or what's wrong.
const char *mailkey_seal(mail_account_t *a, const char *pw, size_t n);

// Open a's password into out (mailseal_open()). NULL, or what's wrong. The caller wipes out.
const char *mailkey_open(const mail_account_t *a, char *out, size_t cap);

// Keys for sealing what other clients keep on the card, from the same base key and owner secret as
// the accounts' and so as short-lived (`config reset` ends them all), and one of its own for each
// use. A new use is a line here and its name in mailkey.c; tests/test_irc_setup.c checks that no
// two uses, nor any use and mail itself, have the same key. A name never changes: what was sealed
// under it would not open.
typedef enum {
    MAILKEY_IRC,                        // the IRC account's password (irc/irc_store.c)
    MAILKEY_SSH_USER,                   // the users' own SSH keys (ssh/sshc_keybase.c)
    MAILKEY_SECRETS,                    // the users' secrets for servers (core/secrets.c)
    MAILKEY_USES
} mailkey_use_t;

// False (out zeroed) if there is no key now (mailkey_unavailable()). The caller wipes it.
bool mailkey_derive(mailkey_use_t use, uint8_t out[MAIL_KEY_LEN]);

#endif
