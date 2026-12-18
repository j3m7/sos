// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// MIME decoding for reading stored mail (docs/design/email-mime.md, email phase 3, #374). Pure C,
// no SDK, host-tested and fuzzed. Every decoder is a small state machine fed in pieces of any
// size (1 byte to all of it, the same output either way), with a bounded state and output bounded
// by its input: nothing holds a whole message, part or header block.
//
// The streaming decoders write through a sink: `out(arg, bytes, n)`, called with n >= 1, any
// number of times per feed. Chains are built by making one decoder's sink feed the next.
//
//   mime_qp_*     quoted-printable (RFC 2045 §6.7)                      mime_qp.c
//   mime_b64_init/feed/end  base64 decoding (RFC 2045 §6.8); the encoder is mime_enc.h  mime_b64.c
//   mime_cs_*     a charset to UTF-8 (§4)                               mime_cs.c
//   mime_safe_*   the last step: text that shows as itself (§5)          mime_cs.c
//   mime_html_*   HTML to text for display (§6)                          mime_html.c
//   mime_hdr_*    header values: RFC 2047, RFC 2231, parameters (§3)     mime_hdr.c
//   mime_save_name  a part's name made safe for one file (§7)            mime_hdr.c
//   mime_parse_*  the part structure of a whole message (§3)             mime_parse.c

#ifndef SOS_MAIL_MIME_H
#define SOS_MAIL_MIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*mime_sink_t)(void *arg, const uint8_t *bytes, size_t n);

// --- quoted-printable -----------------------------------------------------------------------
// "=XX" (hex, either case) is the byte; "=" followed by optional blanks and a line break (CRLF
// or LF) is a soft break and gives nothing; any other "=" sequence passes through as written
// (the "=" and what follows). Everything else passes through. mime_qp_end() writes out what's
// held (a lone "=" or "=X" at the end of input, as written).
typedef struct {
    uint8_t held[3];        // "=", "=X", or "=" and blanks waiting for the line break
    uint8_t n;
    uint8_t blanks;         // blanks after "=" (kept to write out if no line break follows)
} mime_qp_t;
void mime_qp_init(mime_qp_t *q);
void mime_qp_feed(mime_qp_t *q, const uint8_t *in, size_t n, mime_sink_t out, void *arg);
void mime_qp_end(mime_qp_t *q, mime_sink_t out, void *arg);

// --- base64 -----------------------------------------------------------------------------------
// The 64-letter alphabet decoded four letters at a time; every other byte (line breaks, blanks,
// junk) skipped; the first "=" ends the data (what follows is ignored). mime_b64_end() decodes a
// short last quantum as far as it goes (2 letters: 1 byte, 3 letters: 2 bytes, 1 letter: none).
typedef struct {
    uint8_t q[4];
    uint8_t n;
    bool done;              // "=" seen
} mime_b64_t;
void mime_b64_init(mime_b64_t *b);
void mime_b64_feed(mime_b64_t *b, const uint8_t *in, size_t n, mime_sink_t out, void *arg);
void mime_b64_end(mime_b64_t *b, mime_sink_t out, void *arg);

// --- charsets (§4) -----------------------------------------------------------------------------
typedef enum {
    MIME_CS_NONE,           // no charset declared: Windows-1252, but a valid UTF-8 run stays UTF-8
    MIME_CS_UTF8,           // checked: an invalid sequence becomes U+FFFD
    MIME_CS_ASCII,          // declared US-ASCII: bytes over 0x7F become '?'
    MIME_CS_LATIN1,         // ISO-8859-1, read as Windows-1252 (D5)
    MIME_CS_LATIN9,         // ISO-8859-15
    MIME_CS_CP1252,         // Windows-1252
    MIME_CS_UNKNOWN,        // any other name: ASCII as itself, bytes over 0x7F become '?'
} mime_cs_id_t;
// The charset a name means (case-insensitive; aliases: utf8, us, ascii, latin1, iso_8859-1,
// iso8859-1, l1, cp1252, latin-9, iso_8859-15, iso8859-15, ...). NULL or "": MIME_CS_NONE.
mime_cs_id_t mime_cs_lookup(const char *name);

// A charset's bytes to UTF-8. mime_cs_end() writes out a sequence cut by the end of input
// (U+FFFD for a cut UTF-8 sequence; for MIME_CS_NONE, the held bytes as Windows-1252).
typedef struct {
    mime_cs_id_t id;
    uint8_t held[4];        // an unfinished UTF-8 sequence (UTF8 and NONE)
    uint8_t n, need;
} mime_cs_t;
void mime_cs_init(mime_cs_t *c, mime_cs_id_t id);
void mime_cs_feed(mime_cs_t *c, const uint8_t *in, size_t n, mime_sink_t out, void *arg);
void mime_cs_end(mime_cs_t *c, mime_sink_t out, void *arg);

// --- safe output (§5) ---------------------------------------------------------------------------
// UTF-8 in, text that shows as itself out: ESC, the C0 controls other than LF and TAB, DEL and
// the C1 controls (U+0080..U+009F) become '.'; CR LF and a lone CR become LF; an invalid UTF-8
// sequence becomes U+FFFD (EF BF BD). The output never holds a byte < 0x20 other than LF and TAB,
// nor 0x7F, nor C2 80..C2 9F.
typedef struct {
    uint8_t held[4];
    uint8_t n, need;
    bool cr;                // a CR was the last byte (an LF right after it is dropped)
} mime_safe_t;
void mime_safe_init(mime_safe_t *s);
void mime_safe_feed(mime_safe_t *s, const uint8_t *in, size_t n, mime_sink_t out, void *arg);
void mime_safe_end(mime_safe_t *s, mime_sink_t out, void *arg);

// --- HTML to text (§6) ----------------------------------------------------------------------------
// UTF-8 HTML in (after the charset step), UTF-8 text out. Tags removed; block tags become line
// breaks (at most one blank line in a row); li starts "- "; td/th a space; script, style, head
// and comments dropped with their content; <a href="URL">text</a> as "text <URL>" (URL cut to
// MIME_HTML_URL_MAX bytes); numeric and named entities decoded (unknown ones as written); white
// space runs collapsed outside pre. Nothing is refused: broken HTML degrades to text.
#define MIME_HTML_URL_MAX 200
#define MIME_HTML_TAG_MAX 16        // a tag's name, enough to recognise every one that matters
typedef struct {
    uint8_t mode;                   // text, tag, entity, comment, skip-to-end-tag, ...
    uint8_t ret;                    // the mode an entity returns to (text or an href value)
    char tag[MIME_HTML_TAG_MAX + 1];
    uint8_t tag_n;
    bool closing;
    char ent[12];                   // an entity being read
    uint8_t ent_n;
    char attr[8];                   // the attribute name being read (href)
    uint8_t attr_n;
    uint8_t quote;                  // the quote an attribute value is in, or 0
    bool href;                      // the value being read is an <a>'s href
    char url[MIME_HTML_URL_MAX];
    uint16_t url_n;
    bool url_cut;                   // the URL was longer
    uint8_t skip;                   // which element's content is being dropped (script/style/head)
    uint8_t newlines;               // line breaks pending (written before the next text)
    bool space;                     // a blank is pending (collapsed)
    uint8_t pre;                    // in pre (2: just opened)
    bool in_link;
    bool at_start;                  // nothing written yet
    uint8_t dash;                   // "--" tracking inside a comment
} mime_html_t;
void mime_html_init(mime_html_t *h);
void mime_html_feed(mime_html_t *h, const uint8_t *in, size_t n, mime_sink_t out, void *arg);
void mime_html_end(mime_html_t *h, mime_sink_t out, void *arg);

// --- header values (§3, RFC 2047, RFC 2231) --------------------------------------------------------
// A header field's value as shown: RFC 2047 encoded-words (=?charset?B|Q?text?=, up to 200 bytes
// each) decoded, the blank between two adjacent encoded-words dropped and adjacent words in the
// same charset joined as one byte run before the charset step (RFC 2047 §6.2: a character split
// across them comes out whole); the rest taken as MIME_CS_NONE; the whole through mime_safe, with
// line breaks and tabs made blanks. Cut to fit out (cap >= 1) on a UTF-8 boundary, "..." at the
// end when cut. Returns the length written (out is NUL-terminated).
size_t mime_hdr_decode(const char *in, char *out, size_t cap);

// One parameter of a Content-Type or Content-Disposition value ("text/plain; charset=utf-8"):
// `name` (case-insensitive) as a token or a quoted string, or in RFC 2231 form (name*=cs'lang'%XX,
// continuations name*0, name*1*, ... in any order up to 16 pieces), decoded to UTF-8 (2231's
// charset; a plain value that holds RFC 2047 words is 2047-decoded, as some mailers send it), then
// through mime_safe. Cut to fit out (cap >= 1). False if there's no such parameter.
bool mime_hdr_param(const char *value, const char *name, char *out, size_t cap);

// One parameter's value exactly as written: the plain form only (a token, or a quoted string with
// its \ escapes removed), no RFC 2047/2231 decoding, no charset, no safe step. For the multipart
// boundary, which is matched byte for byte against body lines (RFC 2046 §5.1.1), even when it
// looks like an encoded-word or holds 8-bit bytes. False if there's no such parameter or it
// doesn't fit out (cap bytes with its NUL).
bool mime_hdr_param_raw(const char *value, const char *name, char *out, size_t cap);

// The leading token of a Content-Type or Content-Disposition value, lower-cased: "text/plain",
// "attachment". Empty if none. Returns the length.
size_t mime_hdr_token(const char *value, char *out, size_t cap);

// --- saving a part (§7) -----------------------------------------------------------------------------
// A name for the file a part is saved to: `raw` (its filename or name parameter, decoded; may be
// NULL or empty) made into one safe path component; or "part-<part>.<ext>" (`part` its IMAP number
// with '.' made '-', ext from `type`, "text/plain" -> "txt", else "bin"; "message/rfc822" -> "eml")
// when nothing usable is left. Never anything with '/', '\\', a control character, a character FAT
// refused (" * : < > ? |), a leading '.' or blank, a trailing '.' or blank, or more than
// MIME_SAVE_NAME_MAX bytes; it passes path_name_check() (files/path.h). out holds at least
// MIME_SAVE_NAME_MAX + 1 bytes.
#define MIME_SAVE_NAME_MAX 100
void mime_save_name(const char *raw, const char *part, const char *type, char *out);

// --- the part structure (§3) -------------------------------------------------------------------------
#define MIME_PART_NUM_MAX   24      // "1.2.3.4.5.6.7.8" and room
#define MIME_DEPTH_MAX      8       // nested multiparts (and message/rfc822) followed
#define MIME_BOUNDARY_MAX   70      // RFC 2046 §5.1.1
#define MIME_HDR_LINE_MAX   1024    // one unfolded header line; a longer one is cut

typedef enum { MIME_CTE_7BIT, MIME_CTE_8BIT, MIME_CTE_BINARY, MIME_CTE_QP, MIME_CTE_BASE64,
               MIME_CTE_OTHER } mime_cte_t;

// One part as the walker reports it, once its body has ended.
typedef struct {
    char num[MIME_PART_NUM_MAX];    // IMAP numbering: "1", "2.1", "3.1" (inside message/rfc822 3)
    char type[64];                  // "text/plain", lower-case; "text/plain" when there's none
    char charset[32];               // as named, or ""
    char name[128];                 // filename (Content-Disposition, 2231) else Content-Type name
    mime_cte_t cte;
    bool attachment;                // Content-Disposition: attachment
    bool multipart;                 // a container: its body holds the parts reported before it
    bool opaque;                    // a container not opened because of a limit (depth, parts)
    // One rule for readers: `multipart` alone says a part holds others, never `type`. A part
    // whose type names a container but that couldn't be opened for its form (a multipart with
    // no usable boundary, a message/rfc822 directly inside another) is a leaf like any other:
    // multipart and opaque both false, its whole body one part, decoded by its cte.
    uint8_t depth;                  // 0 for the message itself
    uint64_t body_start, body_end;  // the body's bytes in the stream: [start, end)
} mime_part_t;

typedef void (*mime_part_fn)(void *arg, const mime_part_t *part);

// The walker: fed a whole stored message (header and body) in pieces of any size, in order, it
// calls `on_part` for every part as its body ends (leaves before the multipart that holds them),
// the message itself last, at depth 0 with num "" (depth 0 and an empty num always go together).
// A message that isn't multipart is one part, "1", so it gives two reports: "1" at depth 1, then
// the message with the same body range. `multipart` is set on every container (a multipart, or
// an opened message/rfc822 part), and on the message record only when it is multipart. A boundary is
// recognised only as a whole line ("--" boundary, optional "--", optional blanks), so a boundary
// that is a prefix of another doesn't match; a missing closing boundary ends the parts at the end
// of input; multiparts deeper than MIME_DEPTH_MAX are one opaque part. State: about 2.5 KB
// (mime_parse_size(): the 1 KB header line, 8 frames with their boundaries, the current part).
typedef struct mime_parse mime_parse_t;
size_t mime_parse_size(void);
void mime_parse_init(mime_parse_t *p, mime_part_fn on_part, void *arg);
void mime_parse_feed(mime_parse_t *p, const uint8_t *in, size_t n);
void mime_parse_end(mime_parse_t *p);

#endif
