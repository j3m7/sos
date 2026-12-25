// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A user's known hosts (docs/design/ssh-client.md §4): a file in OpenSSH's known_hosts format, read
// as a stream of bytes. Pure C, host tested and fuzzed.
//
// One pass answers for one host: which of its keys the file has, and, given the key a server
// offered, whether it is among them. Names are plain, with '*', '?' and '!', or hashed. What can't be
// compared (a certificate authority of the host's, a name hashed in another way) is counted. A
// line that names the host and can't be used makes the answer KNOWN_BROKEN, never "unknown".

#ifndef SOS_SSHC_KNOWN_H
#define SOS_SSHC_KNOWN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ssh/sshc_target.h"

#define KNOWN_BLOB_MAX 256                              // the longest key taken: P-521 has 172 bytes
#define KNOWN_B64_MAX  ((KNOWN_BLOB_MAX + 2) / 3 * 4)
#define KNOWN_LINE_MAX 1024                             // an RSA key of 4096 bits has 716 characters
#define KNOWN_NAME_MAX (SSHC_HOST_MAX + 8)              // "[<host>]:65535"
// A new line: the name, the type, the key, spaces and the newline.
#define KNOWN_NEW_MAX  (KNOWN_NAME_MAX + 24 + KNOWN_B64_MAX + 4)

// The key types this board can check, in the order they are offered to a server.
enum { KNOWN_ED25519 = 1, KNOWN_P256 = 2, KNOWN_P384 = 4, KNOWN_P521 = 8, KNOWN_OTHER = 16 };

typedef enum {
    KNOWN_NONE,         // the file doesn't name this host
    KNOWN_MATCH,        // the offered key is there for it
    KNOWN_CHANGED,      // it has other keys (known.line: the first)
    KNOWN_REVOKED,      // the offered key is marked @revoked (known.line), for any host
    KNOWN_BROKEN,       // a line that names it can't be used (known.line)
} known_verdict_t;

typedef struct {
    char name[KNOWN_NAME_MAX + 1];
    char b64[KNOWN_B64_MAX + 1];    // the offered key as the file writes it; "": none offered
    unsigned types;                 // KNOWN_*: of the host's keys that aren't revoked
    unsigned unread;                // lines that couldn't be compared
    unsigned match_line, other_line, revoked_line, broken_line;     // 0: none
    // The line being read.
    unsigned line;
    size_t len;
    bool cut;                       // it was longer than the buffer
    char buf[KNOWN_LINE_MAX + 1];
} known_t;

// The name of a host in the file: "<host>", or "[<host>]:<port>" when the port isn't 22. A dot
// at the host's end is left out.
void known_name(const char *host, uint16_t port, char out[KNOWN_NAME_MAX + 1]);

// Start a pass. `blob`: the server's key as sent (NULL: only see what is there). False if the
// key is longer than any this takes.
bool known_start(known_t *k, const char *host, uint16_t port, const uint8_t *blob, size_t len);
void known_feed(known_t *k, const char *data, size_t n);
known_verdict_t known_end(known_t *k);      // after the last byte; k->types is then complete
unsigned known_line(const known_t *k, known_verdict_t v);   // the line it is about, or 0

// Does this line (without its newline) name the host, as known_name() writes it? For `ssh-keygen -F`
// and `-R`. *marked: it is a "@revoked" or another marked line.
bool known_line_names(const char *line, size_t len, const char *name, bool *marked);

// The key's type as SSH names it ("ssh-ed25519"), for one of the four; NULL for any other.
const char *known_blob_type(const uint8_t *blob, size_t len);
// The list for the server, of the types in `types` (all four if it has none of them).
#define KNOWN_ALGOS_MAX 96
void known_algos(unsigned types, char out[KNOWN_ALGOS_MAX]);

// The line that adds a key, with its newline. 0 if it doesn't fit or isn't one of the four types.
size_t known_new_line(const char *host, uint16_t port, const uint8_t *blob, size_t len,
                      char out[KNOWN_NEW_MAX]);

// Standard base64 with padding, NUL-terminated: `out` holds (len + 2) / 3 * 4 + 1 characters.
size_t known_b64(const uint8_t *in, size_t len, char *out);

#endif
