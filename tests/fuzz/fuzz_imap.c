// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/: what an IMAP server sends, and what a client builds from someone else's strings
// (docs/design/email.md §3.1, §6; #374). Input: [split seed][the server's bytes...]. Checked:
//   - the parser makes the same calls (a hash of every call and its arguments) and fails the same
//     way whether the bytes come whole or in pieces whose sizes the seed picks;
//   - strings it hands out stay within their limits;
//   - modified UTF-7: what decodes encodes back to the same bytes, and what encodes decodes back;
//   - a command built with the bytes as an argument has the one safe shape: `tag NAME "quoted"`
//     with no CR, LF or NUL inside the quotes, or a literal whose {n} is its length, and one
//     CRLF at the end.

#include <stdlib.h>
#include <string.h>

#include "mail/imap.h"
#include "mail/mutf7.h"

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
                      const char *text) {
    (void)ctx;
    mix("S", 1);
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

static const imap_handler_t handler = {
    .status = on_status, .cont = on_cont, .capability = on_cap, .number = on_number,
    .list = on_list, .search = on_search, .status_item = on_status_item, .error = on_error,
};

static imap_parser_t parser;

static uint64_t parse(const uint8_t *data, size_t size, uint8_t seed, bool *failed) {
    hash = 14695981039346656037ull;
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
        size_t m = mutf7_decode(a, n, b, sizeof(b));
        if (size && (m != size || memcmp(b, data, size) != 0))
            abort();
    }
}

static char cmd[1400];

static void command(const uint8_t *data, size_t size, bool plus) {
    if (size > 600)
        size = 600;
    imap_cmd_t c;
    imap_cmd_start(&c, cmd, sizeof(cmd), plus, "a1", "SELECT");
    imap_cmd_string(&c, (const char *)data, size);
    size_t n = imap_cmd_end(&c);
    if (!n) {
        if (!memchr(data, 0, size))
            abort();                            // only a NUL is refused here
        return;
    }
    static const char head[] = "a1 SELECT ";
    size_t h = sizeof(head) - 1;
    if (n < h + 2 || memcmp(cmd, head, h) || cmd[n - 2] != '\r' || cmd[n - 1] != '\n')
        abort();
    const char *arg = cmd + h, *end = cmd + n - 2;
    if (*arg == '"') {                          // quoted: no CR, LF, NUL; escapes only before \ "
        const char *q = arg + 1;
        size_t out = 0;
        for (; q < end - 1; q++, out++) {
            if (*q == '\r' || *q == '\n' || *q == 0)
                abort();
            if (*q == '\\') {
                q++;
                if (q >= end - 1 || (*q != '\\' && *q != '"'))
                    abort();
            } else if (*q == '"') {
                abort();
            }
        }
        if (end[-1] != '"' || out != size)
            abort();
        return;
    }
    if (*arg != '{')                            // a literal: {n} or {n+}, CRLF, n bytes
        abort();
    char *e;
    unsigned long len = strtoul(arg + 1, &e, 10);
    if (*e == '+')
        e++;
    if (*e != '}' || e[1] != '\r' || e[2] != '\n' || len != size || (size_t)(end - (e + 3)) != len)
        abort();
    if (!plus && (c.waits != 1 || c.wait_at[0] != (size_t)(e + 3 - cmd)))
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
    command(data, size, seed & 2);
    return 0;
}
