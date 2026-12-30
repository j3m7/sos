// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where a user's known hosts and SSH key are on the card, and reading and changing them
// (docs/design/ssh-client.md §4.1, §5.2): ~/.ssh/ for a user with a home, /var/conf/ssh/ for root.
// Every call runs with the user's own credential. The directory and its files are private when
// made here, and one that belongs to someone else, or that others may write, isn't used.

#ifndef SOS_SSHC_FILES_H
#define SOS_SSHC_FILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "shell/shell.h"
#include "ssh/sshc_key.h"
#include "ssh/sshc_known.h"

#define SSHC_PATH_MAX 80

typedef struct {
    const fs_cred_t *who;
    uint16_t uid;
    char dir[SSHC_PATH_MAX - 24];
    char known[SSHC_PATH_MAX];          // <dir>/known_hosts
    char key[SSHC_PATH_MAX];            // <dir>/id_ed25519.sos
} sshc_place_t;

// The shell's user's place, the card mounted if need be. NULL, or why there is none: no card
// (said already, *said set), or no home.
const char *sshc_place(shell_t *sh, sshc_place_t *p, bool *said);

#define SSHC_KNOWN_FILE_MAX (128u * 1024u)      // a larger known_hosts isn't used

// What the file says about the host: known_start(), every byte, known_end(). A missing file is
// KNOWN_NONE. NULL, or why it can't be used (nothing may be taken for unknown then).
const char *sshc_known_look(const sshc_place_t *p, const char *host, uint16_t port,
                            const uint8_t *blob, size_t len, known_t *k, known_verdict_t *v);
// Add the key, on the card when this returns NULL.
const char *sshc_known_add(shell_t *sh, const sshc_place_t *p, const char *host, uint16_t port,
                           const uint8_t *blob, size_t len);
// Every line that names `name` (known_name()): `show` it, or, with NULL, take it out of the file.
// *lines: how many there were.
const char *sshc_known_edit(shell_t *sh, const sshc_place_t *p, const char *name,
                            void (*show)(shell_t *sh, unsigned number, const char *line),
                            unsigned *lines);

// The user's key. *there: is there a file at all? NULL, or why it can't be used.
const char *sshc_key_load(const sshc_place_t *p, sshc_key_t *k, bool *there);
const char *sshc_key_store(shell_t *sh, const sshc_place_t *p, const sshc_key_t *k);

#endif
