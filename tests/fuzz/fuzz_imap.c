// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/: what an IMAP server sends, and what a client builds from someone else's strings
// (docs/design/email.md §3.1, §6; #374). Input: [split seed][the server's bytes...]. Checked:
//   - the parser makes the same calls (a hash of every call and its arguments; for body
//     sections the data bytes, however they were cut into calls) and fails the same way whether
//     the bytes come whole or in pieces whose sizes the seed picks;
//   - strings it hands out stay within their limits;
//   - modified UTF-7: what decodes encodes back to the same bytes, and what encodes decodes back;
//   - commands built from the bytes (numbers, the client's fixed text, strings; buffers from tiny
//     to large, with or without LITERAL+) walk back to exactly those arguments: each string a
//     quoted string with no CR, LF or NUL or a literal whose {n} is its length, with a wait point
//     after each synchronizing one; and a refusal only for a NUL, more than IMAP_CMD_WAITS waits,
//     or a command that really doesn't fit.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/imap.h"
#include "proto/mutf7.h"

#include "fuzz.h"

static uint64_t hash;

static void mix(const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++)
        hash = (hash ^ b[i]) * 1099511628211ull;
}

static void mix_s(const char *s, size_t cap) {
    size_t n = strlen(s);
    if (n > cap)
        abort();
    mix(s, n + 1);
}

static void on_status(void *ctx, const char *tag, imap_status_t st, const char *code,
                      bool code_cut, const char *text) {
    (void)ctx;
    mix("S", 1);
    mix(&code_cut, 1);
    mix_s(tag, IMAP_TAG_MAX);
    mix(&st, sizeof(st));
    mix_s(code, IMAP_TEXT_MAX);
    mix_s(text, IMAP_TEXT_MAX);
}

static void on_cont(void *ctx, const char *text) {
    (void)ctx;
    mix("C", 1);
    mix_s(text, IMAP_TEXT_MAX);
}

static void on_cap(void *ctx, const char *cap) {
    (void)ctx;
    mix("K", 1);
    mix_s(cap, IMAP_TOKEN_MAX);
}

static void on_number(void *ctx, uint32_t n, const char *what) {
    (void)ctx;
    mix("N", 1);
    mix(&n, sizeof(n));
    mix_s(what, IMAP_TOKEN_MAX);
}

static void on_list(void *ctx, unsigned attrs, char delim, const char *name, size_t name_len,
                    bool cut) {
    (void)ctx;
    if (name_len > IMAP_TOKEN_MAX || name[name_len] != '\0')
        abort();
    mix("L", 1);
    mix(&attrs, sizeof(attrs));
    mix(&delim, 1);
    mix(name, name_len);
    mix(&cut, 1);
}

static void on_search(void *ctx, uint32_t n) {
    (void)ctx;
    mix("Q", 1);
    mix(&n, sizeof(n));
}

static void on_status_item(void *ctx, const char *mailbox, const char *item, uint64_t value) {
    (void)ctx;
    mix("I", 1);
    mix_s(mailbox, IMAP_TOKEN_MAX);
    mix_s(item, IMAP_TOKEN_MAX);
    mix(&value, sizeof(value));
}

static void on_error(void *ctx, const char *what) {
    (void)ctx;
    mix("E", 1);
    mix(what, strlen(what));
}

static void on_fetch(void *ctx, const imap_fetch_t *f) {
    (void)ctx;
    mix("F", 1);
    mix(&f->seq, sizeof(f->seq));
    bool has[6] = {f->has_uid, f->has_flags, f->has_size, f->has_date, f->has_envelope,
                   f->has_modseq};
    mix(has, sizeof(has));
    mix(&f->uid, sizeof(f->uid));
    mix(&f->flags, sizeof(f->flags));
    mix(&f->keywords, sizeof(f->keywords));
    mix(&f->size, sizeof(f->size));
    mix(&f->modseq, sizeof(f->modseq));
    mix_s(f->internaldate, IMAP_DATE_MAX);
    mix_s(f->env.date, IMAP_DATE_MAX);
    mix_s(f->env.subject, IMAP_FIELD_MAX);
    mix_s(f->env.from, IMAP_FIELD_MAX);
    mix_s(f->env.to, IMAP_FIELD_MAX);
    mix_s(f->env.message_id, IMAP_FIELD_MAX);
    mix_s(f->env.in_reply_to, IMAP_FIELD_MAX);
    mix(&f->env.to_count, sizeof(f->env.to_count));
    mix(&f->env.cc_count, sizeof(f->env.cc_count));
}

static void on_part(void *ctx, uint32_t seq, const imap_part_t *pt) {
    (void)ctx;
    mix("P", 1);
    mix(&seq, sizeof(seq));
    mix_s(pt->section, IMAP_SECTION_MAX);
    if (!pt->section[0])
        abort();                                // a reported part always has its section
    mix_s(pt->type, sizeof(pt->type) - 1);
    mix_s(pt->subtype, sizeof(pt->subtype) - 1);
    mix_s(pt->charset, sizeof(pt->charset) - 1);
    mix_s(pt->encoding, sizeof(pt->encoding) - 1);
    mix_s(pt->name, IMAP_PART_NAME_MAX);
    mix_s(pt->disposition, sizeof(pt->disposition) - 1);
    mix(&pt->size, sizeof(pt->size));
}

// Body data: the bytes, not how they were cut into calls.
static bool body_open;

static void on_body(void *ctx, uint32_t seq, const char *section, const uint8_t *data, size_t n,
                    bool done) {
    (void)ctx;
    if (!body_open) {
        mix("B", 1);
        mix(&seq, sizeof(seq));
        mix_s(section, IMAP_TOKEN_MAX);
        body_open = true;
    }
    if (n && !data)
        abort();
    mix(data, n);
    if (done) {
        mix("b", 1);
        body_open = false;
    }
}

static const imap_handler_t handler = {
    .status = on_status, .cont = on_cont, .capability = on_cap, .number = on_number,
    .list = on_list, .search = on_search, .status_item = on_status_item, .error = on_error,
    .fetch = on_fetch, .part = on_part, .body = on_body,
};

static imap_parser_t parser;

static uint64_t parse(const uint8_t *data, size_t size, uint8_t seed, bool *failed) {
    hash = 14695981039346656037ull;
    body_open = false;
    imap_init(&parser, &handler, NULL);
    size_t step = seed ? (size_t)(seed % 17) + 1 : size;
    for (size_t i = 0; i < size;) {
        size_t k = size - i < step ? size - i : step;
        imap_feed(&parser, data + i, k);
        i += k;
        if (seed)
            step = (step * 7 + seed) % 23 + 1;  // uneven pieces
    }
    *failed = imap_failed(&parser);
    return hash;
}

static char a[1200], b[1200];

static void folder_names(const uint8_t *data, size_t size) {
    if (size > 300)
        size = 300;
    size_t n = mutf7_decode((const char *)data, size, a, sizeof(a));
    if (n) {
        size_t m = mutf7_encode(a, n, b, sizeof(b));
        if (m != size || memcmp(b, data, size) != 0)
            abort();                            // one name, one spelling
    }
    n = mutf7_encode((const char *)data, size, a, sizeof(a));
    if (n) {
        // The decoder refuses names with controls or code points the terminal hides (#529): the
        // raw mUTF-7 is shown then. Whatever it does decode is the name encoded.
        size_t m = mutf7_decode(a, n, b, sizeof(b));
        if (size && m && (m != size || memcmp(b, data, size) != 0))
            abort();
    }
}

static char cmd[1400], big[4096];

// The arguments a command was built from, to walk its output against.
typedef struct {
    uint8_t op;                     // 0 number, 1 raw, 2 string
    uint32_t num;
    const char *raw;
    const char *s;
    size_t n;
} arg_t;

static const char *const raws[] = {"(UID FLAGS)", "1:*", "INBOX", "CHARSET UTF-8 SUBJECT", ""};

static void build(imap_cmd_t *c, char *buf, size_t cap, bool plus, const arg_t *args, int nargs) {
    imap_cmd_start(c, buf, cap, plus, "a1", "X");
    for (int i = 0; i < nargs; i++) {
        if (args[i].op == 0)
            imap_cmd_number(c, args[i].num);
        else if (args[i].op == 1)
            imap_cmd_raw(c, args[i].raw);
        else
            imap_cmd_string(c, args[i].s, args[i].n);
    }
}

// Walk one string argument at *q: quoted (no CR, LF, NUL; only \\ and \" escaped) or a literal
// whose {n} is its length; it must be the bytes given.
static const char *walk_string(const char *q, const char *end, const arg_t *want, bool plus,
                               imap_cmd_t *c, unsigned *wait) {
    if (*q == '"') {
        size_t out = 0;
        q++;
        while (q < end && *q != '"') {
            char ch = *q;
            if (ch == '\r' || ch == '\n' || ch == 0)
                abort();
            if (ch == '\\') {
                q++;
                if (q >= end || (*q != '\\' && *q != '"'))
                    abort();
                ch = *q;
            }
            if (out >= want->n || want->s[out] != ch)
                abort();
            out++;
            q++;
        }
        if (q >= end || out != want->n)
            abort();
        return q + 1;
    }
    if (*q != '{')
        abort();
    char *e;
    unsigned long len = strtoul(q + 1, &e, 10);
    if (plus && *e == '+')
        e++;
    if (*e != '}' || e[1] != '\r' || e[2] != '\n' || len != want->n || (size_t)(end - (e + 3)) < len)
        abort();
    q = e + 3;
    if (!plus && (*wait >= c->waits || c->wait_at[(*wait)++] != (size_t)(q - c->buf)))
        abort();                    // a synchronizing literal: its wait point is right here
    if (memcmp(q, want->s, len) != 0)
        abort();
    return q + len;
}

static void commands(const uint8_t *data, size_t size, uint8_t seed) {
    arg_t args[8] = {0};
    int nargs = 0;
    bool nul = false;
    unsigned sync = 0;
    bool plus = seed & 2;
    while (size && nargs < 8) {
        uint8_t op = fuzz_byte(&data, &size) % 3;
        arg_t *ap = &args[nargs++];
        ap->op = op;
        if (op == 0) {
            ap->num = (uint32_t)fuzz_byte(&data, &size) << 24 | (uint32_t)fuzz_byte(&data, &size);
        } else if (op == 1) {
            ap->raw = raws[fuzz_byte(&data, &size) % (sizeof(raws) / sizeof(raws[0]))];
        } else {
            size_t n = fuzz_byte(&data, &size);
            if (n > size)
                n = size;
            ap->s = (const char *)data;
            ap->n = n;
            bool quoted = true;
            for (size_t i = 0; i < n; i++) {
                if (data[i] == 0)
                    nul = true;
                if (data[i] < 0x20 || data[i] > 0x7e)
                    quoted = false;
            }
            sync += !quoted && !plus;
            data += n;
            size -= n;
        }
    }
    size_t cap = 16 + (size_t)(seed >> 2) * 24;     // small buffers too: the out-of-room path
    if (cap > sizeof(cmd))
        cap = sizeof(cmd);
    imap_cmd_t c;
    build(&c, cmd, cap, plus, args, nargs);
    size_t n = imap_cmd_end(&c);
    if (!n) {                       // refused: a NUL, too many waits, or no room
        if (nul || sync > IMAP_CMD_WAITS)
            return;
        imap_cmd_t wide;
        build(&wide, big, sizeof(big), plus, args, nargs);
        size_t need = imap_cmd_end(&wide);
        if (need == 0 || need <= cap)
            abort();                // it would have fitted: refused for no reason
        return;
    }
    if (nul || sync > IMAP_CMD_WAITS || n > cap || cmd[n - 2] != '\r' || cmd[n - 1] != '\n')
        abort();
    const char *q = cmd + 4, *end = cmd + n - 2;  // past "a1 X"
    if (memcmp(cmd, "a1 X", 4) != 0)
        abort();
    unsigned wait = 0;
    for (int i = 0; i < nargs; i++) {
        if (q >= end || *q++ != ' ')
            abort();
        if (args[i].op == 0) {
            char num[12];
            int k = snprintf(num, sizeof(num), "%u", (unsigned)args[i].num);
            if ((size_t)(end - q) < (size_t)k || memcmp(q, num, (size_t)k) != 0)
                abort();
            q += k;
        } else if (args[i].op == 1) {
            size_t k = strlen(args[i].raw);
            if ((size_t)(end - q) < k || memcmp(q, args[i].raw, k) != 0)
                abort();
            q += k;
        } else {
            q = walk_string(q, end, &args[i], plus, &c, &wait);
        }
    }
    if (q != end || wait != c.waits)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t seed = fuzz_byte(&data, &size);
    bool f1, f2;
    uint64_t whole = parse(data, size, 0, &f1);
    uint64_t pieces = parse(data, size, seed | 1, &f2);
    if (whole != pieces || f1 != f2)
        abort();
    folder_names(data, size);
    commands(data, size, seed);
    return 0;
}
