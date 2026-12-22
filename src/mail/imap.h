// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IMAP4rev1 (RFC 3501) as a client reads and writes it: an incremental response parser and a
// command builder (docs/design/email.md §3.1, §6; #374). Pure C (no SDK, no heap), host-tested
// and fuzzed (tests/test_imap.c, fuzz_imap).
//
// The parser takes what the server sends in whatever pieces TLS delivers, one byte state at a
// time with no line buffer, and calls the handler as responses complete. Any split of the input
// gives the same calls. Everything is bounded: a token is kept up to IMAP_TOKEN_MAX bytes (the
// rest counted, the token marked cut), lists nest at most IMAP_DEPTH_MAX deep, a literal is at
// most IMAP_LITERAL_MAX bytes and is never buffered whole. A response the parser can't read is
// reported (handler.error) and skipped to its end, literals included; only input that leaves no
// way to find the next response (an oversized literal, a broken line end) stops it
// (imap_failed()), and the client then drops the connection.
//
// What the server sends is someone else's data, and so is every string the parser hands on: names,
// subjects, addresses, flags, codes, texts, a part's file name and its type. They are raw bytes:
// control characters and escape sequences included ("\x1b[2J" in a sender's name), and a file
// name may be "../../boot.lua". The parser only keeps them in bounds. The caller filters them
// before the terminal sees them (shell output goes through term_out(), docs/design/
// terminal-sink.md) and checks a name with path_remote_name_check() before it names anything on the
// card (docs/design/email.md §6).

#ifndef SOS_MAIL_IMAP_H
#define SOS_MAIL_IMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IMAP_TAG_MAX      15            // a tag we'd recognise (ours are "a1", "a2", ...)
#define IMAP_TOKEN_MAX    255           // bytes of an atom, string or literal kept
#define IMAP_TEXT_MAX     255           // bytes of a status response's code and text kept
#define IMAP_DEPTH_MAX    24            // nesting of ( ) (BODYSTRUCTURE nests the deepest)
#define IMAP_LITERAL_MAX  (64u << 20)   // a larger literal is a protocol error

typedef enum { IMAP_OK, IMAP_NO, IMAP_BAD, IMAP_BYE, IMAP_PREAUTH } imap_status_t;

// --- FETCH (phase 1b) ----------------------------------------------------------------------------

#define IMAP_FIELD_MAX    199           // bytes of an ENVELOPE string kept (subject, an address)
#define IMAP_DATE_MAX     63
#define IMAP_SECTION_MAX  31            // "1.2.3.4" (deeper parts aren't reported)
#define IMAP_PART_NAME_MAX 127          // a part's file name, as sent (RFC 2047/2231 left as is)

// System flags (RFC 3501 §2.3.2); keywords ($Forwarded, ...) are counted, not named.
enum {
    IMAP_FLAG_SEEN     = 1u << 0,
    IMAP_FLAG_ANSWERED = 1u << 1,
    IMAP_FLAG_FLAGGED  = 1u << 2,
    IMAP_FLAG_DELETED  = 1u << 3,
    IMAP_FLAG_DRAFT    = 1u << 4,
    IMAP_FLAG_RECENT   = 1u << 5,
};

// What one FETCH response said about a message. The has_* fields say which items it carried.
// Strings are as the server sent them (RFC 2047 encoded words left as they are), NUL-terminated,
// cut at their limit; an address is "Name <mailbox@host>", "mailbox@host" or "".
typedef struct {
    uint32_t seq;                       // message sequence number
    bool has_uid, has_flags, has_size, has_date, has_envelope, has_modseq;
    uint32_t uid;
    unsigned flags;                     // IMAP_FLAG_*
    unsigned keywords;                  // other flags
    uint32_t size;                      // RFC822.SIZE
    uint64_t modseq;
    char internaldate[IMAP_DATE_MAX + 1];
    struct {
        char date[IMAP_DATE_MAX + 1];
        char subject[IMAP_FIELD_MAX + 1];
        char from[IMAP_FIELD_MAX + 1];      // the first sender address
        char to[IMAP_FIELD_MAX + 1];        // the first recipient
        unsigned to_count, cc_count;
        char message_id[IMAP_FIELD_MAX + 1];
        char in_reply_to[IMAP_FIELD_MAX + 1];
    } env;
} imap_fetch_t;

// One leaf part of a BODYSTRUCTURE (multipart containers aren't reported, nor the parts inside a
// message/rfc822 part). type and subtype are lower case; the rest as sent.
typedef struct {
    char section[IMAP_SECTION_MAX + 1]; // "1", "2.1": what BODY[section] fetches
    char type[24], subtype[40];
    char charset[24];                   // from the parameters; "" if none
    char encoding[24];                  // "7bit", "base64", "quoted-printable", ...
    uint32_t size;                      // bytes of the encoded part
    char name[IMAP_PART_NAME_MAX + 1];  // the disposition's filename, else the type's name
    char disposition[16];               // "attachment", "inline" or ""
} imap_part_t;

// LIST/LSUB name attributes (RFC 3501 §7.2.2, SPECIAL-USE RFC 6154, CHILDREN RFC 3348).
enum {
    IMAP_LIST_NOSELECT     = 1u << 0,
    IMAP_LIST_NOINFERIORS  = 1u << 1,
    IMAP_LIST_HASCHILDREN  = 1u << 2,
    IMAP_LIST_HASNOCHILDREN = 1u << 3,
    IMAP_LIST_NONEXISTENT  = 1u << 4,
    IMAP_LIST_ALL          = 1u << 5,
    IMAP_LIST_ARCHIVE      = 1u << 6,
    IMAP_LIST_DRAFTS       = 1u << 7,
    IMAP_LIST_FLAGGED      = 1u << 8,
    IMAP_LIST_JUNK         = 1u << 9,
    IMAP_LIST_SENT         = 1u << 10,
    IMAP_LIST_TRASH        = 1u << 11,
};

// The calls a parser makes. Any may be NULL. Strings are NUL-terminated copies, cut at their
// limit (`cut` says so where it matters), valid only during the call.
typedef struct {
    // A status response: `tag` is "" for an untagged one ("* OK ..."). `code` is the response
    // code between [ ] without them ("" if none), `text` the human-readable rest. code_cut: the
    // code was longer than IMAP_TEXT_MAX and is cut (a long [CAPABILITY ...] after login: the
    // client asks with CAPABILITY instead of trusting what's left).
    void (*status)(void *ctx, const char *tag, imap_status_t st, const char *code, bool code_cut,
                   const char *text);
    // "+ text": the server waits for the rest of a command (a literal, AUTHENTICATE).
    void (*cont)(void *ctx, const char *text);
    // One capability of "* CAPABILITY ..." (a [CAPABILITY ...] code comes whole in status()).
    void (*capability)(void *ctx, const char *cap);
    // "* n EXISTS", "* n EXPUNGE", "* n RECENT": what is the keyword, upper case.
    void (*number)(void *ctx, uint32_t n, const char *what);
    // "* LIST (attrs) delim name" or LSUB. `delim` is '\0' for NIL. `name` is as sent (modified
    // UTF-7, mutf7.h), name_len bytes, cut if longer than IMAP_TOKEN_MAX.
    void (*list)(void *ctx, unsigned attrs, char delim, const char *name, size_t name_len,
                 bool cut);
    // One number of "* SEARCH ...".
    void (*search)(void *ctx, uint32_t n);
    // One item of "* STATUS mailbox (item value ...)": item upper case (MESSAGES, UIDNEXT, ...).
    void (*status_item)(void *ctx, const char *mailbox, const char *item, uint64_t value);
    // A response that couldn't be read: what was wrong. It is skipped to its end.
    void (*error)(void *ctx, const char *what);
    // A FETCH response, when it ends (also unsolicited flag changes).
    void (*fetch)(void *ctx, const imap_fetch_t *f);
    // A leaf part of message `seq`'s BODYSTRUCTURE, as each one ends (before fetch()).
    void (*part)(void *ctx, uint32_t seq, const imap_part_t *part);
    // Data of a body section (BODY[...], BINARY[...], RFC822[.HEADER|.TEXT]) as it arrives, in
    // pieces: `section` is the item's name as sent ("BODY[1.2]<0>", upper case). The last call
    // has done set (n may be 0); NIL gives one call with done and n 0.
    void (*body)(void *ctx, uint32_t seq, const char *section, const uint8_t *data, size_t n,
                 bool done);
} imap_handler_t;

typedef struct {
    const imap_handler_t *h;
    void *ctx;
    bool failed;
    const char *why;                    // what stopped it
    // Lexer
    uint8_t lex;
    char tok[IMAP_TOKEN_MAX + 1];
    size_t tok_len;                     // bytes kept
    uint32_t tok_total;                 // bytes the token had
    uint8_t tok_kind;                   // atom, quoted or literal
    bool brackets;                      // inside BODY[...] / BINARY[...] (the only bracketed atoms)
    bool lit_plus;                      // "{n+": the '+' seen
    uint32_t lit_left;                  // literal bytes still to come
    uint32_t lit_len;
    bool lit_digits;
    // Grammar
    uint8_t resp;                       // what this response is
    bool skip;                          // unreadable: ignore tokens to the line's end
    bool want_text;                     // the next byte starts a status text
    unsigned depth;                     // ( ) nesting
    unsigned deep;                      // nesting past IMAP_DEPTH_MAX (skipping)
    unsigned word;                      // tokens at depth 0 so far
    unsigned index[IMAP_DEPTH_MAX + 1]; // tokens at each depth in the current list
    char tag[IMAP_TAG_MAX + 1];
    imap_status_t st;
    uint32_t num;
    char code[IMAP_TEXT_MAX + 1];
    size_t code_len;
    bool code_cut;
    char text[IMAP_TEXT_MAX + 1];
    size_t text_len;
    // LIST and STATUS
    unsigned attrs;
    char delim;
    char name[IMAP_TOKEN_MAX + 1];
    size_t name_len;
    uint32_t name_total;
    char item[IMAP_TOKEN_MAX + 1];
    // FETCH
    imap_fetch_t f;
    bool lit_stream;                    // the next string's data goes to body(), not to tok
    bool streaming;                     // the string being read goes to body()
    char section[IMAP_TOKEN_MAX + 1];   // the body item being read
    uint8_t kind[IMAP_DEPTH_MAX + 1];   // what each open list is
    uint8_t env_field;                  // which ENVELOPE address list is open
    unsigned addr_seen;                 // addresses in it so far
    char addr_name[IMAP_FIELD_MAX + 1], addr_mbox[IMAP_FIELD_MAX + 1], addr_host[IMAP_FIELD_MAX + 1];
    imap_part_t part;                   // the leaf part being read
    bool part_live;                     // it has its type: the list is a leaf, report it
    bool body_rfc822;                   // it is a message/rfc822 part
    bool body_text;                     // it is a text/* part
    char param_key[32];
    char sect[IMAP_SECTION_MAX + 1];    // section of the body list open at each depth
    uint8_t sect_len[IMAP_DEPTH_MAX + 1];
    unsigned children[IMAP_DEPTH_MAX + 1];  // parts seen in each multipart
    bool hold;                          // a handler asked to stop after this byte (feed_some)
} imap_parser_t;

void imap_init(imap_parser_t *p, const imap_handler_t *h, void *ctx);

// Take n bytes of the server's stream. Returns false once the parser has failed (see imap_why()):
// nothing more is read after that. It ignores a hold (imap_hold()) but leaves p->hold as it was:
// a caller mixing it with imap_feed_some() clears the hold itself.
bool imap_feed(imap_parser_t *p, const uint8_t *data, size_t n);

// The same, but a handler may set p->hold during a call (imap_hold()): the parser then stops
// right after the byte that made that call and returns how many bytes it used (n if none held).
// The caller keeps the rest and feeds it once it has cleared the hold. A failed parser uses
// nothing more (check imap_failed()).
size_t imap_feed_some(imap_parser_t *p, const uint8_t *data, size_t n);
static inline void imap_hold(imap_parser_t *p) {
    p->hold = true;
}

bool imap_failed(const imap_parser_t *p);
const char *imap_why(const imap_parser_t *p);

// A response code's name and arguments: is `code` (as status() gives it) the code `name` (upper
// case, e.g. "UIDVALIDITY")? Then *args points past the name and its space ("" if none).
bool imap_code_is(const char *code, const char *name, const char **args);

// The number after a code's name ("UIDNEXT 4392" gives 4392). False if it isn't that code or the
// argument isn't a number below 2^32.
bool imap_code_number(const char *code, const char *name, uint32_t *out);

// --- commands ------------------------------------------------------------------------------------
// A command is built into the caller's buffer as `tag NAME args CRLF`. Arguments the caller didn't
// write itself (folder names, search terms, user names) go through imap_cmd_string(), which sends
// them as a quoted string when that is safe and as a literal otherwise, never spliced in raw
// (docs/design/email.md §6). Without LITERAL+ a literal is synchronizing: the client sends the
// command up to each wait point, then waits for the server's "+" before the rest.

#define IMAP_CMD_WAITS 4                // synchronizing literals in one command

typedef struct {
    char *buf;
    size_t cap, len;
    bool bad;                           // didn't fit, or an argument can't be sent
    bool literal_plus;                  // the server has LITERAL+ (or LITERAL- for small ones)
    unsigned waits;
    size_t wait_at[IMAP_CMD_WAITS];     // send up to here, then wait for "+"
} imap_cmd_t;

// Start `tag NAME` in buf (cap bytes). NAME and tag must be atoms (letters, digits, '.', '-').
void imap_cmd_start(imap_cmd_t *c, char *buf, size_t cap, bool literal_plus, const char *tag,
                    const char *name);

// A fixed piece of the command the client's code wrote ("(UID FLAGS)", "1:*", "INBOX"), after a
// space: printable ASCII only, else the command goes bad.
void imap_cmd_raw(imap_cmd_t *c, const char *s);

void imap_cmd_number(imap_cmd_t *c, uint32_t n);

// Someone else's bytes as one argument, after a space: a quoted string if they are printable
// ASCII (with \ and " escaped), else a literal. A NUL can't be sent at all: the command goes bad.
void imap_cmd_string(imap_cmd_t *c, const char *s, size_t n);

// Finish with CRLF. Returns the command's length, or 0 if it went bad.
size_t imap_cmd_end(imap_cmd_t *c);

#endif
