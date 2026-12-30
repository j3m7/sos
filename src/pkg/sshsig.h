// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Signatures as `ssh-keygen -Y sign` makes them (OpenSSH's PROTOCOL.sshsig), and the file of keys trusted to make
// them (docs/design/packages.md §7). Ed25519 with SHA-512 only. No files and no allocation of its own.

#ifndef SOS_SSHSIG_H
#define SOS_SSHSIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SSHSIG_TEXT_MAX 1024        // a signature file at most; an Ed25519 one is about 300 bytes
#define SSHSIG_KEY_NAME_MAX 64

typedef struct {
    uint8_t key[32];                // the key that says it signed: trusted only if it is in the file
    uint8_t sig[64];
} sshsig_t;

// Read a signature file made for `ns` (ssh-keygen's -n). NULL, or why it can't be used (static text).
const char *sshsig_read(const char *text, size_t len, const char *ns, sshsig_t *s);

// Whether s is its key's signature over the message, for `ns`. It doesn't say the key is trusted.
bool sshsig_good(const sshsig_t *s, const char *ns, const void *msg, size_t len);

// Sign the message for `ns` with a key: the signature file, NUL-terminated. Its length, or 0 if it failed.
size_t sshsig_make(const uint8_t seed[32], const uint8_t pub[32], const char *ns, const void *msg, size_t len,
                   char text[SSHSIG_TEXT_MAX]);

// The keys file: a line each, "ssh-ed25519 <base64> [<name>]"; empty lines and ones starting with '#' are
// passed over.
typedef struct {
    unsigned line;                  // its number in the file
    bool ok;                        // false: the line can't be read, and nothing below is set
    uint8_t key[32];
    char name[SSHSIG_KEY_NAME_MAX + 1];     // "" for none; cut if longer, control characters as '?'
} sshsig_key_t;

// The next key: *at and k->line are 0 at first. False when there are no more.
bool sshsig_next_key(const char *text, size_t len, size_t *at, sshsig_key_t *k);

// Whether `key` is in the file, and then *k its line.
bool sshsig_trusted(const char *text, size_t len, const uint8_t key[32], sshsig_key_t *k);

#endif
