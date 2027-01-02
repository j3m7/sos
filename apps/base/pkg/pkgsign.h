// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Signing packages on the board (docs/design/packages.md §7): `pkg key new`, and what `pkg pack -s` signs with. The key
// is a file of its owner's in OpenSSH's format, under a passphrase that is asked for each time; neither is kept.

#ifndef SOS_PKGSIGN_H
#define SOS_PKGSIGN_H

#include <stdbool.h>
#include <stddef.h>

#include "fs/fs.h"
#include "pkg/opensshkey.h"
#include "pkg/sshsig.h"
#include "shell/shell.h"

typedef struct pkgsign pkgsign_t;           // in SRAM, wiped when it is freed

// Read a key file. NULL with *why (static text) if it can't be used.
pkgsign_t *pkgsign_open(const fs_cred_t *who, const char *path, const char **why);
void pkgsign_free(pkgsign_t *s);            // NULL: nothing

// The passphrase, as it was typed: wiped here. NULL, or why not. Once for a key, as the steps below:
// a wrong one needs pkgsign_open() again.
const char *pkgsign_passphrase(pkgsign_t *s, char *pass);

// A few milliseconds of opening the key. True while there is more; then *why is NULL, or says why it isn't open.
bool pkgsign_step(pkgsign_t *s, const char **why);

// Sign PKG's text, once: the private key is wiped. The signature file's text, which `s` holds; NULL if it failed.
const char *pkgsign_sign(pkgsign_t *s, const char *text, size_t len, size_t *sig_len);
const char *pkgsign_by(const pkgsign_t *s);         // the key's name, or its fingerprint if it has none

// `pkg key new <file> [<name>]`; argv[0] is "key". False: not this, and nothing was done.
bool pkgsign_command(shell_t *sh, int argc, char **argv);

#endif
