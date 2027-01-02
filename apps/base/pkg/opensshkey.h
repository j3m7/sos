// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// OpenSSH's private key files (PROTOCOL.key): an Ed25519 key under a passphrase, as ssh-keygen makes them, read
// and written (docs/design/packages.md §7). bcryptkdf.h makes the file's key from the passphrase. Pure: no files,
// no allocation.

#ifndef SOS_OPENSSHKEY_H
#define SOS_OPENSSHKEY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OPENSSHKEY_TEXT_MAX 1024        // a file; an Ed25519 one is about 460 bytes
#define OPENSSHKEY_NAME_MAX 64          // the key's name (ssh-keygen's -C)
#define OPENSSHKEY_SALT     16          // what is written; ssh-keygen's length
#define OPENSSHKEY_SALT_MAX 64
#ifndef OPENSSHKEY_ROUNDS                // fewer in the tests that make many keys
#define OPENSSHKEY_ROUNDS   32          // what is written; ssh-keygen's number
#endif
#define OPENSSHKEY_ROUNDS_MAX 1000
#define OPENSSHKEY_KDF      48          // what the passphrase is made into: AES-256's key and counter

typedef struct {
    uint8_t pub[32];
    uint8_t salt[OPENSSHKEY_SALT_MAX];
    size_t salt_len;
    uint32_t rounds;
    uint8_t sealed[320];
    size_t sealed_len;
    char b64[OPENSSHKEY_TEXT_MAX];      // while it is read: too much for the stack
} opensshkey_t;                         // no secret in it

// Read a file. NULL, or why it can't be used (static text).
const char *opensshkey_read(const char *text, size_t len, opensshkey_t *k);

// The key itself. NULL, or why not: a wrong passphrase, above all. The caller wipes `seed`.
const char *opensshkey_open(const opensshkey_t *k, const uint8_t kdf[OPENSSHKEY_KDF], uint8_t seed[32],
                            char name[OPENSSHKEY_NAME_MAX + 1]);

// A file for a key; `check` is a random number. Its length, or 0 if it can't be made (the name is too long, or
// the cipher failed).
size_t opensshkey_write(const uint8_t seed[32], const uint8_t pub[32], const char *name,
                        const uint8_t salt[OPENSSHKEY_SALT], uint32_t check, const uint8_t kdf[OPENSSHKEY_KDF],
                        char text[OPENSSHKEY_TEXT_MAX]);

// The line of its .pub file, with its '\n'. Its length, or 0.
#define OPENSSHKEY_PUBLIC_MAX (96 + OPENSSHKEY_NAME_MAX)
size_t opensshkey_public(const uint8_t pub[32], const char *name, char text[OPENSSHKEY_PUBLIC_MAX]);

#endif
