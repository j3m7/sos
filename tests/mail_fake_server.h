// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small IMAP server for host tests of src/mail/: it answers each command line as it arrives,
// from a message list the test (or fuzzer) changes between syncs, and can lie in the ways a
// broken or hostile server does. test_mail_sync.c and fuzz_mail_sync.c drive the sync engine
// against it; the connection is a mail_io_t (fake_imap_io()).
//
// It knows what sync.c sends: AUTHENTICATE, EXAMINE, FETCH <from>:* (UID FLAGS RFC822.SIZE),
// UID FETCH <uid> BODY.PEEK[] / BODY.PEEK[HEADER], LOGOUT; anything else gets BAD. A command
// added to the engine adds its answer in fake_imap_answer() (mail_fake_server.c).

#ifndef SOS_MAIL_FAKE_SERVER_H
#define SOS_MAIL_FAKE_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/session.h"

#define FAKE_IMAP_MSGS_MAX 64
#define FAKE_IMAP_TEXT_MAX 200

// What an answer does wrong: `lie` for every answer, plus what `choose` returns for each.
enum {
    FAKE_LIE_BIG       = 1u << 0,   // UID FETCH: a body far larger than the message's size
    FAKE_LIE_TWICE     = 1u << 1,   // UID FETCH: the body, then more data for the same message
    FAKE_LIE_OTHER_SEQ = 1u << 2,   // UID FETCH: the body, then data for the next number
    FAKE_LIE_SECTION   = 1u << 3,   // UID FETCH: BODY[1] instead of the section asked for
    FAKE_NO_EXISTS     = 1u << 4,   // EXAMINE: no EXISTS
    FAKE_NO_UIDVALID   = 1u << 5,   // EXAMINE: no UIDVALIDITY
    FAKE_FETCH_NO      = 1u << 6,   // UID FETCH: NO, no data
    FAKE_EXPUNGE       = 1u << 7,   // FETCH/UID FETCH: the first message expunged mid-answer
    FAKE_JUNK          = 1u << 8,   // untagged lines nobody asked for, before the answer
    FAKE_DROP          = 1u << 9,   // the connection drops after this answer's first line
    FAKE_REFUSE        = 1u << 10,  // NO for the command
    FAKE_LIE_SHORT     = 1u << 11,  // UID FETCH: announce the size, send fewer bytes (the
                                    // literal swallows what follows: the session loses step)
};

typedef struct {
    uint32_t uid;
    unsigned flags;                 // IMAP_FLAG_*
    uint32_t size;                  // generated body of this size when text is empty
    char text[FAKE_IMAP_TEXT_MAX];  // the message as given (fake_imap_add())
} fake_msg_t;

typedef struct {
    fake_msg_t msgs[FAKE_IMAP_MSGS_MAX];    // in sequence order
    unsigned n;
    uint32_t uidvalidity;
    unsigned lie;                           // FAKE_* for every answer
    // More lies per answer: called with the command's name ("EXAMINE", "UID", ...).
    unsigned (*choose)(void *arg, const char *cmd);
    void *choose_arg;
    size_t piece;                           // most bytes per read (uneven pieces), 97 if 0
    size_t out_max;                         // most bytes it sends per connection, 0: no limit
    size_t big;                             // FAKE_LIE_BIG's body, 40000 if 0
    // The connection.
    uint8_t *in;                            // what the server sends
    size_t in_len, in_pos, in_cap;
    char line[1024];                        // the client's line being received
    size_t line_len;
    bool closed;
    unsigned commands;                      // command lines answered on this connection
    unsigned drop_after;                    // FAKE_DROP: lines left before the drop (0: none)
    unsigned list_expunges;                 // EXPUNGEs sent inside a FETCH listing (FAKE_EXPUNGE)
} fake_imap_t;

void fake_imap_init(fake_imap_t *s);        // no messages, UIDVALIDITY 1000, no lies
void fake_imap_free(fake_imap_t *s);
// A new connection: the greeting queued, nothing received.
void fake_imap_connect(fake_imap_t *s);
mail_io_t fake_imap_io(fake_imap_t *s);

// A message at the end: with this subject (the test's), or generated to `size` bytes.
void fake_imap_add(fake_imap_t *s, uint32_t uid, unsigned flags, const char *subject);
void fake_imap_add_sized(fake_imap_t *s, uint32_t uid, unsigned flags, uint32_t size);
void fake_imap_drop(fake_imap_t *s, uint32_t uid);
// A message's bytes (generated ones into buf, which needs size bytes); its length in *n.
const char *fake_imap_body(const fake_imap_t *s, unsigned i, char *buf, size_t *n);

// Answer one command line (without CRLF), as srv_write() does on CRLF.
void fake_imap_answer(fake_imap_t *s, const char *line);

#endif
