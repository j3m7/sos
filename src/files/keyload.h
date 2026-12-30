// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A signing key read from its file (core/keyfile.h), for `verify`, `signkey` and `sign`. Both halves are
// there in the end, and belong together. The key and the file's text are in SRAM, and wiped; the text is
// freed as soon as it is read.

#ifndef SOS_KEYLOAD_H
#define SOS_KEYLOAD_H

#include <stdbool.h>

#include "core/keyfile.h"
#include "core/updtrust.h"
#include "fs/fs.h"
#include "shell/shell.h"

typedef struct {
    keyfile_t key;
    bool shared;                        // a private key that its group or others may read
} keyload_t;

// The file at `path`, an absolute one, read as `who`. NULL, and why in *why.
keyload_t *keyload_open(const fs_cred_t *who, const char *path, const char **why);
// A long call, for a step of its own: the public half made from the private one, and compared with the
// file's. NULL, or why the key is no good. Nothing to do for a public key.
const char *keyload_check(keyload_t *k);
void keyload_free(keyload_t *k);        // NULL is fine

// What `cmd` says, as messages, of a key it was given: a private one that others can read, one that
// this board trusts, a public development key (docs/design/signing.md §8).
void keyload_warn(shell_t *sh, const char *cmd, const char *name, const keyload_t *k, const updtrust_t *t);

#endif
