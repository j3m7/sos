// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Sealing a mail account's password (docs/design/email-sync.md §2). Pure C over wolfCrypt,
// host-tested; the board's keys come through mail/mailkey.h.
//
//   account key = HKDF-SHA256(ikm  = mail seal base (KEYPROV_MAIL_SEAL_BASE, from the root secret),
//                             salt = the owner secret (core/config.h),
//                             info = "SOS v1 mail account key")
//
// One account key per board and owner, the same for all its accounts (the info is constant):
// what ties a password to its account is the associated data. The password is sealed with
// AES-256-GCM (core/seal.h) under that key, with a random nonce and the account's bound lines
// (mail_account_aad(): v, owner, name, host, port, smtp, smtp_port, smtp_tls, user, from) as associated data. So:
// - a card read elsewhere doesn't give the password: the key needs this board's root secret;
// - `config reset` erases the owner secret, and with it the account key: the passwords on
//   the card can't be opened any more (crypto-erasure, as for encrypted cards);
// - an account file edited to send the password to another host, port or user, or renamed to
//   another account, no longer opens.

#ifndef SOS_MAIL_MAILSEAL_H
#define SOS_MAIL_MAILSEAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/account.h"

#define MAIL_KEY_LEN 32

// The account key for this base key and owner secret. False (out zeroed) on failure.
bool mailseal_account_key(const uint8_t base[MAIL_KEY_LEN], const uint8_t *owner,
                          size_t owner_len, uint8_t out[MAIL_KEY_LEN]);

// A password as an account may hold it: 1-128 bytes, none of them a control character (so no
// NUL, CR or LF; spaces and UTF-8 are fine). NULL, or what's wrong.
const char *mailseal_password_check(const char *pw, size_t n);

// Seal the password (n bytes) into a->sealed for a's bound lines, with randomness from rnd.
// NULL, or what's wrong (a->sealed_len is then 0).
const char *mailseal_seal(const uint8_t key[MAIL_KEY_LEN],
                          bool (*rnd)(void *ctx, uint8_t *out, size_t len), void *rctx,
                          mail_account_t *a, const char *pw, size_t n);

// Open a's password into out (cap bytes, at least MAIL_PASSWORD_MAX + 1) as a C string. NULL,
// or what's wrong (out is then zeroed). The caller wipes out after use.
const char *mailseal_open(const uint8_t key[MAIL_KEY_LEN], const mail_account_t *a, char *out,
                          size_t cap);

#endif
