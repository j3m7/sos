// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Sealing the IRC account's password for the settings file (irc_conf.h), as a mail account's is
// (mail/mailseal.h): AES-256-GCM (core/seal.h) under a key of this board and its owner
// (mail/mailkey.h's MAILKEY_IRC), with the settings it is for as associated data. So it
// opens only on this board, until `config reset`, and only for the same user, server, port and
// account. The nickname isn't bound: it can change alone. Pure C over wolfCrypt, host-tested
// with the settings file (tests/test_irc_setup.c).

#ifndef SOS_IRC_SECRET_H
#define SOS_IRC_SECRET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/seal.h"
#include "irc/irc_conf.h"

// Seal the password (n bytes) into c->sealed. False (none kept) if it can't be.
bool irc_secret_seal(const uint8_t key[SEAL_KEY_LEN],
                     bool (*rnd)(void *ctx, uint8_t *out, size_t len), void *rctx, irc_conf_t *c,
                     const char *pw, size_t n);
// c's password into out (IRC_PASS_MAX + 1 bytes), a C string. False (out zeroed) if there is
// none or it doesn't open. The caller wipes out.
bool irc_secret_open(const uint8_t key[SEAL_KEY_LEN], const irc_conf_t *c, char *out);

#endif
