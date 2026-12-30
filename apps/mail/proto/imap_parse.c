// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IMAP responses, incrementally (see imap.h). Two layers:
//   - the lexer takes one byte at a time: atoms (BODY[...] kept whole, spaces and parentheses
//     inside the brackets included), quoted strings, literals ({n} and ~{n}), parentheses, line
//     ends, and a status response's code and text;
//   - the grammar gets whole tokens and knows which response it is in: the first words choose,
//     the rest is read for that response or skipped.
// Neither keeps a line: a token is kept up to IMAP_TOKEN_MAX bytes, a literal is counted down as
// it arrives, and the grammar stores only what its callbacks need.

#include "proto/imap.h"

#include <stdio.h>
#include <string.h>

enum {                                  // lexer states
    L_START,                            // between tokens
    L_ATOM,
    L_QUOTED,
    L_QESC,                             // after '\' in a quoted string
    L_TILDE,                            // after '~' (literal8 "~{n}")
    L_LITNUM,                           // "{" digits
    L_LITCR,                            // after "}": CR LF
    L_LITLF,
    L_LITERAL,                          // lit_left bytes of data
    L_CR,                               // after CR: LF
    L_TEXTSTART,                        // a status text: "[code] text" or "text"
    L_CODE,
    L_TEXT,
};

enum { TK_ATOM, TK_QUOTED, TK_LITERAL };

enum {                                  // what the response is (grammar)
    R_NONE,
    R_UNTAGGED,                         // "*" seen
    R_TAGGED,                           // a tag seen
    R_CONT,                             // "+": text follows
    R_STATUS,                           // "OK|NO|BAD|BYE|PREAUTH": text follows
    R_CAPA,
    R_NUMBER,                           // "* n": the keyword follows
    R_NUMKW,                            // "* n EXISTS" ...
    R_LIST,
    R_SEARCH,
    R_STATUSITEMS,
    R_FETCH,                            // "* n FETCH (...)"
    R_OTHER,                            // a response this parser doesn't read: skipped quietly
};

enum {                                  // what an open list is, in a FETCH (kind[depth])
    K_SKIP,                             // not read
    K_ATTS,                             // the FETCH items: name value name value ...
    K_FLAGS,
    K_MODSEQ,                           // MODSEQ (n)
    K_ENV,                              // ENVELOPE
    K_ADDRS,                            // one of its address lists
    K_ADDR,                             // (name adl mailbox host)
    K_BODY,                             // a body: a leaf part, or a multipart once its first
    K_MULTI,                            //   element is a list
    K_PARAMS,                           // a leaf part's parameters: key value ...
    K_DISP,                             // (disposition (params))
    K_DPARAMS,
};

// --- small helpers -------------------------------------------------------------------------------

static char upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

// Is the token (an atom) the keyword `kw` (upper case), in any case?
static bool tok_is(const imap_parser_t *p, const char *kw) {
    if (p->tok_kind != TK_ATOM || p->tok_total != p->tok_len)
        return false;
    size_t i = 0;
    for (; kw[i] && i < p->tok_len; i++)
        if (upper(p->tok[i]) != kw[i])
            return false;
    return kw[i] == '\0' && i == p->tok_len;
}

// The token as a number: an atom of 1-10 digits below 2^32 (or 2^64 for wide).
static bool tok_number(const imap_parser_t *p, uint64_t *out, bool wide) {
    if (p->tok_kind != TK_ATOM || p->tok_len == 0 || p->tok_len != p->tok_total ||
        p->tok_len > (wide ? 20u : 10u))
        return false;
    uint64_t v = 0;
    for (size_t i = 0; i < p->tok_len; i++) {
        char c = p->tok[i];
        if (c < '0' || c > '9')
            return false;
        uint64_t d = (uint64_t)(c - '0');
        if (v > (UINT64_MAX - d) / 10)
            return false;
        v = v * 10 + d;
    }
    if (!wide && v > UINT32_MAX)
        return false;
    *out = v;
    return true;
}

static bool tok_nil(const imap_parser_t *p) {
    return tok_is(p, "NIL");
}

// A body section being streamed ends early: its last call (done) still comes, as imap.h promises.
static void stream_end(imap_parser_t *p) {
    if (p->streaming) {
        p->streaming = false;
        p->h->body(p->ctx, p->f.seq, p->section, NULL, 0, true);
    }
    p->lit_stream = false;
}

static void fail(imap_parser_t *p, const char *why) {
    stream_end(p);
    if (!p->failed) {
        p->failed = true;
        p->why = why;
    }
}

// The response can't be read: say so once, and ignore the rest of it.
static void bad(imap_parser_t *p, const char *what) {
    stream_end(p);
    if (p->skip)
        return;
    p->skip = true;
    if (p->h->error)
        p->h->error(p->ctx, what);
}

static bool append(char *buf, size_t *len, size_t cap, char c) {
    if (*len < cap) {
        buf[(*len)++] = c;
        return true;
    }
    return false;
}

static void reset_response(imap_parser_t *p) {
    p->resp = R_NONE;
    p->skip = false;
    p->want_text = false;
    p->depth = p->deep = 0;
    p->word = 0;
    p->tag[0] = '\0';
    p->code_len = p->text_len = 0;
    p->code_cut = false;
    p->attrs = 0;
    p->delim = '\0';
    p->name_len = 0;
    p->name_total = 0;
    p->name[0] = p->item[0] = '\0';
    p->lit_stream = false;
    p->section[0] = '\0';
    memset(&p->part, 0, sizeof(p->part));      // nothing carries over to the next response
    p->part_live = false;
}

// --- grammar -------------------------------------------------------------------------------------

static const struct {
    const char *word;
    unsigned bit;
} list_attrs[] = {
    {"\\NOSELECT", IMAP_LIST_NOSELECT},       {"\\NOINFERIORS", IMAP_LIST_NOINFERIORS},
    {"\\HASCHILDREN", IMAP_LIST_HASCHILDREN}, {"\\HASNOCHILDREN", IMAP_LIST_HASNOCHILDREN},
    {"\\NONEXISTENT", IMAP_LIST_NONEXISTENT}, {"\\ALL", IMAP_LIST_ALL},
    {"\\ARCHIVE", IMAP_LIST_ARCHIVE},         {"\\DRAFTS", IMAP_LIST_DRAFTS},
    {"\\FLAGGED", IMAP_LIST_FLAGGED},         {"\\JUNK", IMAP_LIST_JUNK},
    {"\\SENT", IMAP_LIST_SENT},               {"\\TRASH", IMAP_LIST_TRASH},
};

// A string argument (atom, quoted or literal) kept in name[] with its full length.
static void take_name(imap_parser_t *p) {
    memcpy(p->name, p->tok, p->tok_len);
    p->name[p->tok_len] = '\0';
    p->name_len = p->tok_len;
    p->name_total = p->tok_total;
}

static void upper_copy(char *out, const char *in, size_t n) {
    for (size_t i = 0; i < n; i++)
        out[i] = upper(in[i]);
    out[n] = '\0';
}

// The first word after "*": what the untagged response is.
static void untagged_kind(imap_parser_t *p) {
    uint64_t n;
    if (tok_number(p, &n, false)) {
        p->num = (uint32_t)n;
        p->resp = R_NUMBER;
    } else if (tok_is(p, "OK") || tok_is(p, "NO") || tok_is(p, "BAD") || tok_is(p, "BYE") ||
               tok_is(p, "PREAUTH")) {
        p->st = tok_is(p, "OK") ? IMAP_OK : tok_is(p, "NO") ? IMAP_NO : tok_is(p, "BAD") ? IMAP_BAD
              : tok_is(p, "BYE") ? IMAP_BYE : IMAP_PREAUTH;
        p->resp = R_STATUS;
        p->want_text = true;
    } else if (tok_is(p, "CAPABILITY")) {
        p->resp = R_CAPA;
    } else if (tok_is(p, "LIST") || tok_is(p, "LSUB")) {
        p->resp = R_LIST;
    } else if (tok_is(p, "SEARCH")) {
        p->resp = R_SEARCH;
    } else if (tok_is(p, "STATUS")) {
        p->resp = R_STATUSITEMS;
    } else if (p->tok_kind == TK_ATOM && p->tok_len && p->tok[0] >= '0' && p->tok[0] <= '9') {
        bad(p, "a message number that isn't one");   // too large, or digits and more
    } else if (p->tok_kind == TK_ATOM) {
        p->resp = R_OTHER;                      // FLAGS, ENABLED, ID, NAMESPACE, ...
    } else {
        bad(p, "an untagged response without a keyword");
    }
}


// --- FETCH ---------------------------------------------------------------------------------------

// The token (a string: atom, quoted or literal; NIL as "") into out, cut to cap - 1 bytes.
static void tok_copy(const imap_parser_t *p, char *out, size_t cap) {
    size_t n = tok_nil(p) ? 0 : p->tok_len;
    if (n > cap - 1)
        n = cap - 1;
    memcpy(out, p->tok, n);
    out[n] = '\0';
}

static void lower_copy(const imap_parser_t *p, char *out, size_t cap) {
    tok_copy(p, out, cap);
    for (char *q = out; *q; q++)
        if (*q >= 'A' && *q <= 'Z')
            *q = (char)(*q - 'A' + 'a');
}

// Is the FETCH item named in p->item one whose value is message data (streamed to body())?
static bool body_item(const char *item) {
    return !strncmp(item, "BODY[", 5) || !strncmp(item, "BINARY[", 7) ||
           !strncmp(item, "BODY.PEEK[", 10) || !strncmp(item, "BINARY.PEEK[", 12) ||
           !strcmp(item, "RFC822") || !strcmp(item, "RFC822.HEADER") || !strcmp(item, "RFC822.TEXT");
}

static const struct {
    const char *word;
    unsigned bit;
} system_flags[] = {
    {"\\SEEN", IMAP_FLAG_SEEN},       {"\\ANSWERED", IMAP_FLAG_ANSWERED},
    {"\\FLAGGED", IMAP_FLAG_FLAGGED}, {"\\DELETED", IMAP_FLAG_DELETED},
    {"\\DRAFT", IMAP_FLAG_DRAFT},     {"\\RECENT", IMAP_FLAG_RECENT},
};

// A leaf part's disposition: its position among the fields (RFC 3501 §7.4.2 body-ext-1part).
static unsigned disposition_index(const imap_parser_t *p) {
    return p->body_text ? 9 : p->body_rfc822 ? 11 : 8;
}

static void part_begin(imap_parser_t *p);

// A token inside a FETCH's lists, at position `at` of the list open at p->depth.
static void fetch_token(imap_parser_t *p, unsigned at) {
    imap_fetch_t *f = &p->f;
    uint64_t v;
    switch (p->kind[p->depth]) {
    case K_ATTS:
        if (at % 2 == 0) {                      // an item's name
            if (p->tok_kind != TK_ATOM) {
                bad(p, "a FETCH item that isn't a name");
                return;
            }
            upper_copy(p->item, p->tok, p->tok_len);
            p->lit_stream = false;              // set for exactly one value: this item's
            if (body_item(p->item)) {           // its value is data: straight to body()
                memcpy(p->section, p->item, p->tok_len + 1);
                p->lit_stream = p->h->body != NULL;
            }
            return;
        }
        if (body_item(p->item)) {               // the value, already streamed (or NIL)
            if (p->tok_kind == TK_ATOM && !tok_nil(p)) {
                bad(p, "a body section whose value is a word");
                return;
            }
            if (tok_nil(p) && p->h->body)
                p->h->body(p->ctx, f->seq, p->section, NULL, 0, true);
            p->lit_stream = false;
        } else if (!strcmp(p->item, "UID")) {
            if (!tok_number(p, &v, false)) {
                bad(p, "a UID that isn't a number");
                return;
            }
            if (f->has_uid && f->uid != (uint32_t)v) {   // whose data is it, then?
                bad(p, "a FETCH response with two different UIDs");
                return;
            }
            f->uid = (uint32_t)v;
            f->has_uid = true;
        } else if (!strcmp(p->item, "RFC822.SIZE")) {
            if (!tok_number(p, &v, false)) {
                bad(p, "a size that isn't a number");
                return;
            }
            f->size = (uint32_t)v;
            f->has_size = true;
        } else if (!strcmp(p->item, "INTERNALDATE")) {
            tok_copy(p, f->internaldate, sizeof(f->internaldate));
            f->has_date = true;
        }
        return;                                 // other items: not read
    case K_FLAGS:
        if (p->tok_kind == TK_ATOM) {
            char w[IMAP_TOKEN_MAX + 1];
            upper_copy(w, p->tok, p->tok_len);
            for (size_t i = 0; i < sizeof(system_flags) / sizeof(system_flags[0]); i++)
                if (!strcmp(w, system_flags[i].word)) {
                    f->flags |= system_flags[i].bit;
                    return;
                }
            f->keywords++;
        }
        return;
    case K_MODSEQ:
        if (at == 0 && tok_number(p, &v, true)) {
            f->modseq = v;
            f->has_modseq = true;
        }
        return;
    case K_ENV:
        switch (at) {
        case 0: tok_copy(p, f->env.date, sizeof(f->env.date)); break;
        case 1: tok_copy(p, f->env.subject, sizeof(f->env.subject)); break;
        case 8: tok_copy(p, f->env.in_reply_to, sizeof(f->env.in_reply_to)); break;
        case 9: tok_copy(p, f->env.message_id, sizeof(f->env.message_id)); break;
        default: break;                         // NIL address lists
        }
        return;
    case K_ADDR:
        if (at == 0)
            tok_copy(p, p->addr_name, sizeof(p->addr_name));
        else if (at == 2)
            tok_copy(p, p->addr_mbox, sizeof(p->addr_mbox));
        else if (at == 3)
            tok_copy(p, p->addr_host, sizeof(p->addr_host));
        return;
    case K_BODY:                                // a leaf part's fields
        switch (at) {
        case 0:
            part_begin(p);
            lower_copy(p, p->part.type, sizeof(p->part.type));
            break;
        case 1:
            lower_copy(p, p->part.subtype, sizeof(p->part.subtype));
            p->body_text = !strcmp(p->part.type, "text");
            p->body_rfc822 = !strcmp(p->part.type, "message") &&
                             (!strcmp(p->part.subtype, "rfc822") ||
                              !strcmp(p->part.subtype, "global"));
            break;
        case 5: lower_copy(p, p->part.encoding, sizeof(p->part.encoding)); break;
        case 6:
            if (tok_number(p, &v, false))
                p->part.size = (uint32_t)v;
            break;
        default: break;
        }
        return;
    case K_PARAMS:
    case K_DPARAMS:
        if (at % 2 == 0) {
            lower_copy(p, p->param_key, sizeof(p->param_key));
        } else if (p->kind[p->depth] == K_PARAMS && !strcmp(p->param_key, "charset")) {
            tok_copy(p, p->part.charset, sizeof(p->part.charset));
        } else if (p->kind[p->depth] == K_PARAMS && !strcmp(p->param_key, "name") &&
                   !p->part.name[0]) {
            tok_copy(p, p->part.name, sizeof(p->part.name));
        } else if (p->kind[p->depth] == K_DPARAMS && !strcmp(p->param_key, "filename")) {
            tok_copy(p, p->part.name, sizeof(p->part.name));    // the filename wins
        }
        return;
    case K_DISP:
        if (at == 0)
            lower_copy(p, p->part.disposition, sizeof(p->part.disposition));
        return;
    default:
        return;
    }
}

// A body list opens at depth d + 1 as element `at` of the list at depth d (K_ATTS or K_MULTI):
// its section is the parent's, then ".n" (the top-level body starts empty).
static void body_open(imap_parser_t *p, unsigned d, bool child) {
    unsigned base = d >= 1 && p->kind[d] == K_MULTI ? p->sect_len[d] : 0;
    unsigned len = base;
    if (child) {
        char num[12];
        int k = snprintf(num, sizeof(num), "%s%u", base ? "." : "", ++p->children[d]);
        if (base + (unsigned)k <= IMAP_SECTION_MAX) {
            memcpy(p->sect + base, num, (size_t)k);
            len = base + (unsigned)k;
        } else {
            len = IMAP_SECTION_MAX + 1;         // too deep to name: its parts aren't reported
        }
    }
    p->kind[d + 1] = K_BODY;
    p->sect_len[d + 1] = (uint8_t)(len > IMAP_SECTION_MAX ? IMAP_SECTION_MAX + 1 : len);
    p->children[d + 1] = 0;
    p->part_live = false;                       // a leaf only once its type comes (part_begin)
}

// What a list opening at depth d + 1, as element `at` of the list at depth d, is.
static void fetch_open(imap_parser_t *p, unsigned d, unsigned at) {
    uint8_t parent = p->kind[d];
    uint8_t k = K_SKIP;
    if (parent == K_ATTS && at % 2 == 1) {
        if (body_item(p->item)) {               // message data must be a string, not a list
            p->lit_stream = false;
            bad(p, "a body section whose value is a list");
        } else if (!strcmp(p->item, "FLAGS")) {
            k = K_FLAGS;
            p->f.has_flags = true;
            p->f.flags = p->f.keywords = 0;     // a second FLAGS replaces the first
        } else if (!strcmp(p->item, "MODSEQ")) {
            k = K_MODSEQ;
        } else if (!strcmp(p->item, "ENVELOPE")) {
            k = K_ENV;
            memset(&p->f.env, 0, sizeof(p->f.env));     // so does a second ENVELOPE
        } else if (!strcmp(p->item, "BODYSTRUCTURE") || !strcmp(p->item, "BODY")) {
            body_open(p, d, false);
            return;
        }
    } else if (parent == K_ENV && at >= 2 && at <= 7) {
        k = K_ADDRS;
        p->env_field = (uint8_t)at;
        p->addr_seen = 0;
    } else if (parent == K_ADDRS) {
        k = K_ADDR;
        p->addr_name[0] = p->addr_mbox[0] = p->addr_host[0] = '\0';
    } else if (parent == K_BODY && at == 0) {   // a list first: this body is a multipart
        p->kind[d] = K_MULTI;
        body_open(p, d, true);
        return;
    } else if (parent == K_MULTI && p->index[d] == at + 1 && at == p->children[d]) {
        body_open(p, d, true);                  // another of its parts (before its subtype)
        return;
    } else if (parent == K_BODY && at == 2) {
        k = K_PARAMS;
    } else if (parent == K_BODY && at == disposition_index(p)) {
        k = K_DISP;
    } else if (parent == K_DISP && at == 1) {
        k = K_DPARAMS;
    }
    p->kind[d + 1] = k;
}

// A leaf body's first token: a new part (its section from the list's).
static void part_begin(imap_parser_t *p) {
    memset(&p->part, 0, sizeof(p->part));
    p->part_live = true;
    p->body_text = p->body_rfc822 = false;
    unsigned len = p->sect_len[p->depth];
    if (len == 0) {
        strcpy(p->part.section, "1");           // a message that isn't multipart: part 1
    } else if (len <= IMAP_SECTION_MAX) {
        memcpy(p->part.section, p->sect, len);
        p->part.section[len] = '\0';
    }
}

// Append s to an envelope field (IMAP_FIELD_MAX bytes), as much as fits.
static void cat(char *out, size_t *len, const char *s) {
    while (*s && *len < IMAP_FIELD_MAX)
        out[(*len)++] = *s++;
}

// The list at depth d closes.
static void fetch_close(imap_parser_t *p, unsigned d) {
    imap_fetch_t *f = &p->f;
    switch (p->kind[d]) {
    case K_ENV:
        f->has_envelope = true;
        break;
    case K_ADDR:
        if (!p->addr_host[0])
            break;                              // a group's start or end: not an address
        p->addr_seen++;
        if (p->env_field == 5)
            f->env.to_count++;
        else if (p->env_field == 6)
            f->env.cc_count++;
        if (p->addr_seen == 1 && (p->env_field == 2 || p->env_field == 5)) {
            char *out = p->env_field == 2 ? f->env.from : f->env.to;
            size_t len = 0;                     // "Name <mailbox@host>" or "mailbox@host", cut
            if (p->addr_name[0]) {
                cat(out, &len, p->addr_name);
                cat(out, &len, " <");
            }
            cat(out, &len, p->addr_mbox);
            cat(out, &len, "@");
            cat(out, &len, p->addr_host);
            if (p->addr_name[0])
                cat(out, &len, ">");
            out[len] = '\0';
        }
        break;
    case K_BODY:                                // a leaf part, read: report it
        // Only a list that was a leaf (its type came): an empty body list "()" or one whose
        // first element was skipped reports nothing, never the last part read.
        if (p->part_live && p->part.section[0] && p->part.type[0] && p->h->part)
            p->h->part(p->ctx, f->seq, &p->part);
        p->part_live = false;
        break;
    default:
        break;
    }
}

// A token (atom, quoted string or literal; in p->tok) at the current depth.
static void g_token(imap_parser_t *p) {
    if (p->skip)
        return;
    unsigned at = p->depth == 0 ? p->word++ : p->index[p->depth]++;
    if (p->depth > 0) {
        switch (p->resp) {
        case R_LIST:                            // attributes, the list at word 2
            if (p->depth == 1 && p->index[0] == 2 && p->tok_kind == TK_ATOM) {
                char a[IMAP_TOKEN_MAX + 1];
                upper_copy(a, p->tok, p->tok_len);
                for (size_t i = 0; i < sizeof(list_attrs) / sizeof(list_attrs[0]); i++)
                    if (!strcmp(a, list_attrs[i].word))
                        p->attrs |= list_attrs[i].bit;
            }
            return;
        case R_STATUSITEMS:                     // item value item value ... in the list
            if (p->depth != 1)
                return;
            if (at % 2 == 0) {
                if (p->tok_kind != TK_ATOM) {
                    bad(p, "a STATUS item that isn't a word");
                    return;
                }
                upper_copy(p->item, p->tok, p->tok_len);
            } else {
                uint64_t v;
                if (!tok_number(p, &v, true)) {
                    bad(p, "a STATUS value that isn't a number");
                    return;
                }
                if (p->h->status_item)
                    p->h->status_item(p->ctx, p->name, p->item, v);
            }
            return;
        case R_FETCH:
            fetch_token(p, at);
            return;
        default:
            return;                             // lists in other responses: not read here
        }
    }
    if (at == 0) {
        if (tok_is(p, "*")) {
            p->resp = R_UNTAGGED;
        } else if (tok_is(p, "+")) {
            p->resp = R_CONT;
            p->want_text = true;
        } else if (p->tok_kind == TK_ATOM && p->tok_total > IMAP_TAG_MAX) {
            bad(p, "a tag longer than 15 characters");      // not ours: never cut to match one
        } else if (p->tok_kind == TK_ATOM) {
            memcpy(p->tag, p->tok, p->tok_len);
            p->tag[p->tok_len] = '\0';
            p->resp = R_TAGGED;
        } else {
            bad(p, "a response that doesn't start with a tag, * or +");
        }
        return;
    }
    switch (p->resp) {
    case R_UNTAGGED:
        untagged_kind(p);
        return;
    case R_TAGGED:
        if (tok_is(p, "OK") || tok_is(p, "NO") || tok_is(p, "BAD")) {
            p->st = tok_is(p, "OK") ? IMAP_OK : tok_is(p, "NO") ? IMAP_NO : IMAP_BAD;
            p->resp = R_STATUS;
            p->want_text = true;
        } else {
            bad(p, "a tagged response that isn't OK, NO or BAD");
        }
        return;
    case R_NUMBER:
        if ((tok_is(p, "FETCH") || tok_is(p, "EXPUNGE")) && p->num == 0) {
            bad(p, "message number 0");         // sequence numbers start at 1 (EXISTS may be 0)
        } else if (tok_is(p, "EXISTS") || tok_is(p, "EXPUNGE") || tok_is(p, "RECENT")) {
            upper_copy(p->item, p->tok, p->tok_len);
            p->resp = R_NUMKW;
        } else if (tok_is(p, "FETCH")) {
            memset(&p->f, 0, sizeof(p->f));
            p->f.seq = p->num;
            p->resp = R_FETCH;
        } else {
            p->resp = R_OTHER;
        }
        return;
    case R_CAPA:
        if (p->tok_kind == TK_ATOM && p->h->capability) {
            char cap[IMAP_TOKEN_MAX + 1];
            upper_copy(cap, p->tok, p->tok_len);
            p->h->capability(p->ctx, cap);
        }
        return;
    case R_SEARCH: {
        uint64_t n;
        if (!tok_number(p, &n, false))
            bad(p, "a SEARCH result that isn't a number");
        else if (p->h->search)
            p->h->search(p->ctx, (uint32_t)n);
        return;
    }
    case R_LIST:
        if (at == 3) {                          // the hierarchy delimiter: one character or NIL
            if (tok_nil(p))
                p->delim = '\0';
            else if (p->tok_kind == TK_QUOTED && p->tok_len == 1)
                p->delim = p->tok[0];
            else
                bad(p, "a LIST delimiter that isn't one character");
        } else if (at == 4) {
            take_name(p);
        } else if (at == 2) {
            bad(p, "LIST attributes that aren't a list");
        }
        return;
    case R_STATUSITEMS:
        if (at == 2)
            take_name(p);
        else
            bad(p, "a STATUS response without its list");
        return;
    case R_FETCH:
        bad(p, at == 3 ? "a FETCH response without its list"
                       : "a FETCH response with words after its list");
        return;
    default:
        return;                                 // R_NUMKW extras, R_OTHER
    }
}

static void g_open(imap_parser_t *p) {
    if (p->deep || p->depth == IMAP_DEPTH_MAX) {
        p->deep++;
        bad(p, "lists nested too deep");
        return;
    }
    if (!p->skip) {
        if (p->depth == 0) {
            p->index[0] = p->word++;            // which word this list is
            if (p->resp == R_STATUSITEMS && p->index[0] != 3)
                bad(p, "a STATUS response without its list");
            if (p->resp == R_LIST && p->index[0] != 2)
                bad(p, "a LIST response with an extra list");
            if (p->resp == R_FETCH) {
                if (p->index[0] != 3)
                    bad(p, "a FETCH response with an extra list");
                p->kind[1] = K_ATTS;
            }
        } else {
            unsigned at = p->index[p->depth]++;
            if (p->resp == R_FETCH)
                fetch_open(p, p->depth, at);
        }
    }
    p->depth++;
    p->index[p->depth] = 0;
}

static void g_close(imap_parser_t *p) {
    if (p->deep) {
        p->deep--;
        return;
    }
    if (p->depth == 0) {
        bad(p, "a ')' without its '('");
        return;
    }
    if (p->resp == R_FETCH && !p->skip)
        fetch_close(p, p->depth);
    p->lit_stream = false;                      // a body item with no value: nothing streams
    p->depth--;
}

static void g_end(imap_parser_t *p) {
    if (!p->skip && (p->depth || p->deep))
        bad(p, "a list that isn't closed");
    if (!p->skip) {
        const imap_handler_t *h = p->h;
        p->code[p->code_len] = '\0';
        p->text[p->text_len] = '\0';
        switch (p->resp) {
        case R_STATUS:
            if (h->status)
                h->status(p->ctx, p->tag, p->st, p->code, p->code_cut, p->text);
            break;
        case R_CONT:
            if (h->cont)
                h->cont(p->ctx, p->text);
            break;
        case R_NUMKW:
            if (h->number)
                h->number(p->ctx, p->num, p->item);
            break;
        case R_FETCH:
            if (p->word < 4)
                bad(p, "a FETCH response without its list");
            else if (h->fetch)
                h->fetch(p->ctx, &p->f);
            break;
        case R_LIST:
            if (p->word < 5)
                bad(p, "a LIST response cut short");
            else if (h->list)
                h->list(p->ctx, p->attrs, p->delim, p->name, p->name_len,
                        p->name_total > p->name_len);
            break;
        case R_UNTAGGED:
        case R_TAGGED:
        case R_NUMBER:
            bad(p, "a response cut short");
            break;
        case R_NONE:
            break;                              // an empty line: nothing
        default:
            break;
        }
    }
    reset_response(p);
}

// --- lexer ---------------------------------------------------------------------------------------

static void tok_start(imap_parser_t *p, uint8_t kind) {
    p->tok_kind = kind;
    p->tok_len = 0;
    p->tok_total = 0;
    // A body item's value (BODY[...] "..." or {n}), inside the FETCH list: its data goes to
    // body() as it comes.
    p->streaming = kind != TK_ATOM && p->lit_stream && !p->skip && p->depth > 0;
}

static void tok_add(imap_parser_t *p, char c) {
    if (p->streaming) {
        p->h->body(p->ctx, p->f.seq, p->section, (const uint8_t *)&c, 1, false);
        return;
    }
    if (p->tok_len < IMAP_TOKEN_MAX)
        p->tok[p->tok_len++] = c;
    if (p->tok_total < UINT32_MAX)
        p->tok_total++;
}

static void tok_done(imap_parser_t *p) {
    if (p->streaming) {
        p->streaming = false;
        p->h->body(p->ctx, p->f.seq, p->section, NULL, 0, true);
    }
    p->tok[p->tok_len] = '\0';
    g_token(p);
}

// After a token: the grammar may want the next bytes as a status text.
static void after_token(imap_parser_t *p) {
    p->lex = p->want_text ? L_TEXTSTART : L_START;
    p->want_text = false;
}

static bool control(unsigned char c) {
    return c < 0x20 || c == 0x7f;
}

// Inside BODY[...] an atom takes spaces and parentheses too ("BODY[HEADER.FIELDS (SUBJECT)]"),
// never a '{', '"', control byte or line end: a literal always starts a literal.
static bool atom_char(const imap_parser_t *p, unsigned char c) {
    if (control(c) || c == '{' || c == '"')
        return false;
    if (p->brackets)
        return true;
    return c != ' ' && c != '(' && c != ')';
}

// A '[' starts a section only after BODY, BODY.PEEK, BINARY, BINARY.PEEK or BINARY.SIZE: in any
// other atom (a keyword, a Gmail label, a mailbox name) it is an ordinary character, and spaces,
// parentheses and literals keep their meaning. (Counting every '[' let a keyword like "$x["
// turn a following literal - message content - into protocol: #375 review.)
static bool section_start(const imap_parser_t *p) {
    static const char *const names[] = {"BODY", "BODY.PEEK", "BINARY", "BINARY.PEEK",
                                        "BINARY.SIZE"};
    if (p->tok_total != p->tok_len)
        return false;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        size_t n = strlen(names[i]), k = 0;
        if (n != p->tok_len)
            continue;
        while (k < n && upper(p->tok[k]) == names[i][k])
            k++;
        if (k == n)
            return true;
    }
    return false;
}

// "{n}" CRLF read: the n bytes of data follow (none for {0}).
static void literal_begin(imap_parser_t *p) {
    tok_start(p, TK_LITERAL);
    p->lit_left = p->lit_len;
    if (p->lit_left == 0) {
        tok_done(p);
        after_token(p);
    } else {
        p->lex = L_LITERAL;
    }
}

static void line_end(imap_parser_t *p) {
    g_end(p);
    p->lex = L_START;
}

// One byte. Returns true if the byte must be looked at again in the new state.
static bool lex_byte(imap_parser_t *p, unsigned char c) {
    switch (p->lex) {
    case L_START:
        if (c == ' ')
            return false;
        if (c == '\r') {
            p->lex = L_CR;
        } else if (c == '\n') {
            line_end(p);                        // a bare LF: taken as a line end
        } else if (c == '(') {
            g_open(p);
        } else if (c == ')') {
            g_close(p);
        } else if (c == '"') {
            tok_start(p, TK_QUOTED);
            p->lex = L_QUOTED;
        } else if (c == '{') {
            p->lit_len = 0;
            p->lit_digits = false;
            p->lit_plus = false;
            p->lex = L_LITNUM;
        } else if (c == '~') {
            p->lex = L_TILDE;
        } else if (control(c)) {
            bad(p, "a control byte outside a string");      // consumed: not an atom
        } else {
            tok_start(p, TK_ATOM);
            p->brackets = false;
            p->lex = L_ATOM;
            return true;
        }
        return false;
    case L_TILDE:
        if (c == '{') {
            p->lit_len = 0;
            p->lit_digits = false;
            p->lit_plus = false;
            p->lex = L_LITNUM;
            return false;
        }
        tok_start(p, TK_ATOM);                  // just an atom starting with '~'
        tok_add(p, '~');
        p->brackets = false;
        p->lex = L_ATOM;
        return true;
    case L_ATOM:
        if (atom_char(p, c)) {
            if (c == '[' && !p->brackets && section_start(p))
                p->brackets = true;
            else if (c == ']' && p->brackets)
                p->brackets = false;
            tok_add(p, (char)c);
            return false;
        }
        p->brackets = false;
        tok_done(p);
        if (c == ' ') {
            after_token(p);
            return false;
        }
        p->want_text = false;                   // no text after a line end or '('
        p->lex = L_START;
        return true;
    case L_QUOTED:
        if (c == '"') {
            tok_done(p);
            after_token(p);
        } else if (c == '\\') {
            p->lex = L_QESC;
        } else if (c == '\r' || c == '\n') {
            bad(p, "a quoted string cut by a line end");
            p->lex = L_START;
            return true;
        } else {
            tok_add(p, (char)c);
        }
        return false;
    case L_QESC:
        if (c == '\r' || c == '\n') {
            bad(p, "a quoted string cut by a line end");
            p->lex = L_START;
            return true;
        }
        if (c != '\\' && c != '"')
            bad(p, "a quoted string with an escape other than \\\\ or \\\"");
        tok_add(p, (char)c);
        p->lex = L_QUOTED;
        return false;
    case L_LITNUM:
        if (c >= '0' && c <= '9' && !p->lit_plus) {
            uint32_t d = (uint32_t)(c - '0');
            if (p->lit_len > (IMAP_LITERAL_MAX - d) / 10) {
                fail(p, "a literal larger than 64 MB");
                return false;
            }
            p->lit_len = p->lit_len * 10 + d;
            p->lit_digits = true;
        } else if (c == '+' && p->lit_digits && !p->lit_plus) {
            p->lit_plus = true;                 // "{n+}": non-synchronizing (taken from servers too)
        } else if (c == '}' && p->lit_digits) {
            p->lex = L_LITCR;
        } else {
            fail(p, "a broken literal");
        }
        return false;
    case L_LITCR:
        if (c == '\r')
            p->lex = L_LITLF;
        else if (c == '\n')
            literal_begin(p);                   // a bare LF
        else
            fail(p, "a literal without its line end");
        return false;
    case L_LITLF:
        if (c == '\n')
            literal_begin(p);
        else
            fail(p, "a literal without its line end");
        return false;
    case L_LITERAL:
        tok_add(p, (char)c);
        if (--p->lit_left == 0) {
            tok_done(p);
            after_token(p);
        }
        return false;
    case L_CR:
        if (c != '\n') {
            fail(p, "a CR without LF");
            return false;
        }
        line_end(p);
        return false;
    case L_TEXTSTART:
        if (c == '[') {
            p->lex = L_CODE;
            return false;
        }
        p->lex = L_TEXT;
        return true;
    case L_CODE:
        if (c == ']') {
            p->lex = L_TEXT;
            return false;
        }
        if (c == '\r' || c == '\n') {
            bad(p, "a response code without its ']'");
            p->lex = L_START;
            return true;
        }
        if (!append(p->code, &p->code_len, IMAP_TEXT_MAX, (char)c))
            p->code_cut = true;
        return false;
    case L_TEXT:
        if (c == '\r' || c == '\n') {
            p->lex = L_START;
            return true;
        }
        if (c == ' ' && p->text_len == 0 && p->code_len)
            return false;                       // the space after "]"
        append(p->text, &p->text_len, IMAP_TEXT_MAX, (char)c);
        return false;
    }
    return false;
}

// --- public --------------------------------------------------------------------------------------

void imap_init(imap_parser_t *p, const imap_handler_t *h, void *ctx) {
    memset(p, 0, sizeof(*p));
    static const imap_handler_t none = {0};
    p->h = h ? h : &none;
    p->ctx = ctx;
    reset_response(p);
}

static size_t feed(imap_parser_t *p, const uint8_t *data, size_t n, bool stop_on_hold) {
    size_t i = 0;
    while (i < n && !p->failed && !(stop_on_hold && p->hold)) {
        if (p->lex == L_LITERAL && p->streaming) {      // a body's data: in one piece
            size_t k = n - i < p->lit_left ? n - i : p->lit_left;
            p->h->body(p->ctx, p->f.seq, p->section, data + i, k, false);
            p->lit_left -= (uint32_t)k;
            i += k;
            if (p->lit_left == 0) {
                tok_done(p);
                after_token(p);
            }
            continue;
        }
        unsigned char c = data[i++];
        int again = 0;
        while (lex_byte(p, c) && !p->failed && ++again < 4) {
        }
    }
    return i;
}

bool imap_feed(imap_parser_t *p, const uint8_t *data, size_t n) {
    feed(p, data, n, false);
    return !p->failed;
}

size_t imap_feed_some(imap_parser_t *p, const uint8_t *data, size_t n) {
    return feed(p, data, n, true);
}

bool imap_failed(const imap_parser_t *p) {
    return p->failed;
}

const char *imap_why(const imap_parser_t *p) {
    return p->failed ? p->why : "";
}

bool imap_code_is(const char *code, const char *name, const char **args) {
    size_t i = 0;
    for (; name[i]; i++)
        if (upper(code[i]) != name[i])
            return false;
    if (code[i] != '\0' && code[i] != ' ')
        return false;
    if (args)
        *args = code[i] ? code + i + 1 : code + i;
    return true;
}

bool imap_code_number(const char *code, const char *name, uint32_t *out) {
    const char *a;
    if (!imap_code_is(code, name, &a) || !*a)
        return false;
    uint64_t v = 0;
    size_t k = 0;
    for (; a[k] >= '0' && a[k] <= '9'; k++) {
        v = v * 10 + (uint64_t)(a[k] - '0');
        if (v > UINT32_MAX || k >= 10)
            return false;
    }
    if (k == 0 || (a[k] != '\0' && a[k] != ' '))
        return false;
    *out = (uint32_t)v;
    return true;
}
