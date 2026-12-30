// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A draft as `mail send` reads it (docs/design/email-send.md §3): a few header fields, an empty
// line, the body. Pure C, fed in pieces of any size (any split gives the same result), bounded,
// host-tested and fuzzed. Drafts live on the card where SFTP, SSH and Lua can write them, so this
// is input to check, never trusted text.
//
// Fields: To, Cc, Bcc, Subject, and In-Reply-To and References (which `mail reply` writes), each
// at most once, names in any case. Anything else before the empty line is refused with its line
// number: another field, a line that isn't a field, a continuation line (one starting with a
// space or tab). Addresses follow a narrow grammar (draft_addr_ok()) so that every one that
// passes can go into RCPT TO:<...> and a header with no quoting or escaping. The body is UTF-8
// with no NUL and no control character but tab; CRLF is taken as LF. Caps: 4 KB of header block,
// 256 KB of body, 20 recipients, 200 bytes of subject; parsing stops at the first byte past one.
//
// What comes out is parsed: addresses (with display names), the subject, the message ids. The
// body isn't kept: an optional callback gets it a piece at a time, each piece ending at a line
// end or not, already checked up to that point (the message builder streams it on). A piece
// that turns out bad (a NUL later in the same line) has already gone to the callback, so a
// caller that writes the body somewhere throws it away when the parse fails.

#ifndef SOS_MAIL_DRAFT_H
#define SOS_MAIL_DRAFT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DRAFT_RCPT_MAX    20
#define DRAFT_ADDR_MAX    254             // RFC 5321 §4.5.3.1.3
#define DRAFT_LOCAL_MAX   64
#define DRAFT_NAME_MAX    128             // bytes of a display name
#define DRAFT_SUBJECT_MAX 200
#define DRAFT_IDS_MAX     998             // bytes of In-Reply-To or References
#define DRAFT_ID_MAX      985             // bytes of one <id>: "In-Reply-To: " and it fit 998
#define DRAFT_HEADER_MAX  4096            // the header block, line ends included
#define DRAFT_BODY_MAX    (256u << 10)

typedef enum {
    DRAFT_TO,
    DRAFT_CC,
    DRAFT_BCC,
} draft_kind_t;

typedef struct {
    char addr[DRAFT_ADDR_MAX + 1];
    char name[DRAFT_NAME_MAX + 1];        // "" if none
    draft_kind_t kind;
} draft_rcpt_t;

// A piece of the body: n bytes (no line end in them), then eol if a line ended there.
typedef void (*draft_body_fn)(void *ctx, const char *data, size_t n, bool eol);

typedef struct {
    // What was parsed.
    draft_rcpt_t *rcpt;                   // the caller's (draft_init()), `slots` of them
    unsigned slots;
    unsigned nrcpt;                       // all of them, more than `slots` when it is short
    char subject[DRAFT_SUBJECT_MAX + 1];
    char in_reply_to[DRAFT_IDS_MAX + 1];
    char references[DRAFT_IDS_MAX + 1];
    uint32_t body_len;                    // bytes of body (LF line ends counted as 1)
    bool body_ascii;                      // all of it 7-bit
    uint32_t longest_line;                // bytes of its longest line
    // Why not ("" if fine), and the line it's about (0: the draft as a whole).
    char error[128];
    unsigned error_line;
    // The parser.
    draft_body_fn body_fn;
    void *body_ctx;
    unsigned line_no;
    uint32_t header_bytes;
    bool in_body, cr, failed, done;
    unsigned seen;                        // fields seen (bits)
    char line[DRAFT_HEADER_MAX];
    size_t len;
    uint32_t line_len;                    // the body line so far
    uint8_t utf8_left;                    // continuation bytes still due
    uint8_t utf8_lead;                    // the sequence's first byte (for its second's range)
    uint8_t utf8_pos;
} draft_t;

// `rcpt`: where the recipients go, DRAFT_RCPT_MAX slots for them all. With fewer (2 at least) each
// one past them is checked and counted all the same, in the last slot: enough for `mail drafts`,
// which shows the first and how many (#1374: 7 KB for 20).
void draft_init(draft_t *d, draft_rcpt_t *rcpt, unsigned slots, draft_body_fn fn, void *ctx);

// Feed n bytes. False once the draft has failed (draft.error says why); nothing more is read.
bool draft_feed(draft_t *d, const char *data, size_t n);

// The end of the draft. False if it fails (no empty line after the fields, no recipient, the
// body ends inside a UTF-8 sequence, ...).
bool draft_end(draft_t *d);

// One address as the grammar takes it: local@domain, the local part a dot-atom of 1-64, the domain
// letters, digits, '-' and '.' with at least one dot and no empty or '-'-edged label, 254 at most.
bool draft_addr_ok(const char *addr, size_t n);

// In-Reply-To and References as the draft takes them: message ids "<left@right>" (printable
// ASCII, no '<' inside, exactly one '@', at most DRAFT_ID_MAX bytes with the brackets) separated
// by spaces, at least one.
bool draft_ids_ok(const char *v, size_t n);

#endif
