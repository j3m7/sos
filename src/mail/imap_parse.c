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

#include "mail/imap.h"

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
    R_OTHER,                            // a response this parser doesn't read: skipped quietly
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

static void fail(imap_parser_t *p, const char *why) {
    if (!p->failed) {
        p->failed = true;
        p->why = why;
    }
}

// The response can't be read: say so once, and ignore the rest of it.
static void bad(imap_parser_t *p, const char *what) {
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
        if (tok_is(p, "EXISTS") || tok_is(p, "EXPUNGE") || tok_is(p, "RECENT")) {
            upper_copy(p->item, p->tok, p->tok_len);
            p->resp = R_NUMKW;
        } else {
            p->resp = R_OTHER;                  // FETCH (phase 1b), others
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
        } else {
            p->index[p->depth]++;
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
}

static void tok_add(imap_parser_t *p, char c) {
    if (p->tok_len < IMAP_TOKEN_MAX)
        p->tok[p->tok_len++] = c;
    if (p->tok_total < UINT32_MAX)
        p->tok_total++;
}

static void tok_done(imap_parser_t *p) {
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

bool imap_feed(imap_parser_t *p, const uint8_t *data, size_t n) {
    for (size_t i = 0; i < n && !p->failed; i++) {
        unsigned char c = data[i];
        int again = 0;
        while (lex_byte(p, c) && !p->failed && ++again < 4) {
        }
    }
    return !p->failed;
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
