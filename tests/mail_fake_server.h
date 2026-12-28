// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small IMAP server for host tests of src/mail/: it answers each command line as it arrives,
// from a message list the test (or fuzzer) changes between syncs, and can lie in the ways a
// broken or hostile server does. test_mail_sync.c and fuzz_mail_sync.c drive the sync engine
// against it; the connection is a mail_io_t (fake_imap_io()).
//
// It knows what sync.c sends: AUTHENTICATE, EXAMINE, SELECT, FETCH <from>:* (UID FLAGS
// RFC822.SIZE), UID FETCH <uid> BODY.PEEK[] / BODY.PEEK[HEADER], UID STORE <set> +FLAGS/-FLAGS,
// UID MOVE <set> <folder>, UID COPY <set> <folder>, UID EXPUNGE <set>, LOGOUT; anything else
// gets BAD. STORE/MOVE/COPY/EXPUNGE refuse (BAD) on a folder opened with EXAMINE, and MOVE /
// UID EXPUNGE without their capability. A command
// added to the engine adds its answer in fake_imap_answer() (mail_fake_server.c).

#ifndef SOS_MAIL_FAKE_SERVER_H
#define SOS_MAIL_FAKE_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/session.h"

#define FAKE_IMAP_MSGS_MAX 128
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
    FAKE_MOVE_QUIET    = 1u << 12,  // UID MOVE: done, but no EXPUNGE responses for it
    // UID FETCH of a set (#439): per message, from choose(arg, "UID FETCH msg") for each one
    // (the bits above apply per message too, FETCH_NO and EXPUNGE to the command).
    FAKE_SKIP_MSG      = 1u << 13,  // this message is left out of the answer
    FAKE_WRONG_UID     = 1u << 14,  // its body labelled with another message's UID
    FAKE_UID_AFTER     = 1u << 15,  // the UID item after the body, not before
    FAKE_NO_UID        = 1u << 16,  // no UID item at all
    FAKE_REORDER       = 1u << 17,  // the command's messages answered last first
    FAKE_LIST_SHORT    = 1u << 18,  // FETCH (the listing): the second row left out, still OK
};

typedef struct {
    uint32_t uid;
    unsigned flags;                 // IMAP_FLAG_*
    uint32_t size;                  // generated body of this size when text is empty
    char text[FAKE_IMAP_TEXT_MAX];  // the message as given (fake_imap_add())
    unsigned lie;                   // FAKE_LIE_* for this message alone, when its whole body is
                                    // asked for (its header is answered as it is, #484)
} fake_msg_t;

enum {
    FAKE_CAP_MOVE       = 1u << 0,          // MOVE (RFC 6851)
    FAKE_CAP_UIDPLUS    = 1u << 1,          // UIDPLUS: UID EXPUNGE (RFC 4315)
    FAKE_CAP_NONE       = 1u << 2,          // none of them (caps 0 means all, like Gmail)
    FAKE_CAP_SPECIALUSE = 1u << 3,          // SPECIAL-USE: LIST shows \Trash, \Sent (RFC 6154)
};

// Another folder: where MOVE and COPY put messages, listed by LIST.
#define FAKE_IMAP_BOXES_MAX 8
#define FAKE_IMAP_BOX_MSGS  32
typedef struct {
    char name[320];                         // as LIST gives it (and MOVE must name it); longer
                                            // than IMAP_TOKEN_MAX for a cut name (#564)
    bool trash;                             // \Trash in LIST (with SPECIAL-USE)
    bool sent;                              // \Sent in LIST (with SPECIAL-USE): test_mail_cmd
    fake_msg_t msgs[FAKE_IMAP_BOX_MSGS];    // what arrived, with the UIDs given here
    unsigned n;
    uint32_t uidnext;
} fake_box_t;

#define FAKE_IMAP_LOG_MAX 8192
#define FAKE_IMAP_ANSWERS_MAX 512

// One UID FETCH answer's body as sent (#439): the UID it was labelled with (0: none), under
// which UIDVALIDITY, and its literal's bytes (FNV-1a hash and length), unless `known` is false:
// a lie that leaves the literal swallowing what follows (FAKE_LIE_SHORT).
typedef struct {
    uint32_t uidvalidity, label, hash, len;
    bool known;
} fake_answer_t;
#define FAKE_IMAP_OPS_MAX 64

// What a MOVE or COPY did: a message (its UID here) to a folder (the name as received).
typedef struct {
    uint32_t uid;
    bool copy;                              // COPY (the message stays) rather than MOVE
    char to[320];                           // the target, as a box name holds it
} fake_op_t;

typedef struct {
    fake_msg_t msgs[FAKE_IMAP_MSGS_MAX];    // in sequence order
    unsigned n;
    uint32_t uidvalidity;
    unsigned lie;                           // FAKE_* for every answer
    // More lies per answer: called with the command's name ("EXAMINE", "FETCH"), for UID
    // commands with the subcommand too ("UID FETCH", "UID MOVE").
    unsigned (*choose)(void *arg, const char *cmd);
    void *choose_arg;
    size_t piece;                           // most bytes per read (uneven pieces), 97 if 0
    size_t out_max;                         // most bytes it sends per connection, 0: no limit
    size_t big;                             // FAKE_LIE_BIG's body, 40000 if 0
    // The connection.
    uint8_t *in;                            // what the server sends
    size_t in_len, in_pos, in_cap;
    char line[2048];                        // the client's command being received, literals
                                            // turned into quoted strings
    char raw[2048];                         // the same as it came (for the log)
    size_t raw_len;
    size_t literal_left;                    // bytes of a literal still to come
    size_t literal_skip;                    // ...of one too long for line[], counted, not kept
    size_t literal_bytes;                   // bytes of such literals received (APPEND's message)
    unsigned appends;                       // APPENDs answered OK
    size_t line_len;
    bool closed;
    unsigned commands;                      // command lines answered on this connection
    char delim;                             // LIST's hierarchy delimiter; 0: '/'
    unsigned caps;                          // FAKE_CAP_*; 0: MOVE and UIDPLUS
    char log[FAKE_IMAP_LOG_MAX];            // every command line received, '\n' after each
    size_t log_len;                         // (kept across connections; the test clears it)
    fake_op_t ops[FAKE_IMAP_OPS_MAX];       // MOVEs and COPYs done, in order
    unsigned nops;
    unsigned expunged;                      // messages removed by MOVE or UID EXPUNGE
    bool selected;                          // SELECT (not EXAMINE) on this connection
    unsigned drop_after;                    // FAKE_DROP: lines left before the drop (0: none)
    unsigned list_expunges;                 // EXPUNGEs sent inside a FETCH listing (FAKE_EXPUNGE)
    fake_box_t boxes[FAKE_IMAP_BOXES_MAX];  // other folders; with none, MOVE and COPY to any
    unsigned nboxes;                        // name are taken (ops[] says what was done)
    fake_answer_t answers[FAKE_IMAP_ANSWERS_MAX];   // every UID FETCH answer, kept across
    unsigned nanswers;                      // connections (the test clears it)
    bool hashing;                           // put() adds to hash/hash_len (a literal)
    uint32_t hash, hash_len;
} fake_imap_t;

// FNV-1a over n bytes, continuing from h (start with FAKE_FNV_BASIS): what answers[] holds.
#define FAKE_FNV_BASIS 2166136261u
uint32_t fake_fnv(uint32_t h, const void *data, size_t n);

void fake_imap_init(fake_imap_t *s);        // no messages, UIDVALIDITY 1000, no lies
void fake_imap_free(fake_imap_t *s);
// A new connection: the greeting queued, nothing received.
void fake_imap_connect(fake_imap_t *s);
mail_io_t fake_imap_io(fake_imap_t *s);

// A message at the end: with this subject (the test's), or generated to `size` bytes.
void fake_imap_add(fake_imap_t *s, uint32_t uid, unsigned flags, const char *subject);
// The same with a Message-ID header (NULL: none, as fake_imap_add()).
void fake_imap_add_id(fake_imap_t *s, uint32_t uid, unsigned flags, const char *subject,
                      const char *message_id);
void fake_imap_add_sized(fake_imap_t *s, uint32_t uid, unsigned flags, uint32_t size);
void fake_imap_drop(fake_imap_t *s, uint32_t uid);
// A message's flags, as if another client changed them; false if there's no such UID.
bool fake_imap_set_flags(fake_imap_t *s, uint32_t uid, unsigned flags);
// Another folder (a MOVE/COPY target; trash: \Trash in LIST), and one by name (NULL if none).
fake_box_t *fake_imap_add_box(fake_imap_t *s, const char *name, bool trash);
fake_box_t *fake_imap_box(fake_imap_t *s, const char *name);
// A message's bytes (generated ones into buf, which needs size bytes); its length in *n.
const char *fake_imap_body(const fake_imap_t *s, unsigned i, char *buf, size_t *n);

// Untagged lines of the test's own, from choose(): they come before the answer.
void fake_imap_say(fake_imap_t *s, const char *text);

// Answer one command line (without CRLF), as srv_write() does on CRLF.
void fake_imap_answer(fake_imap_t *s, const char *line);

#endif
