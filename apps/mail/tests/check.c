// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// check <list> <made>: messages as text (apps/mail/proto/mime_text.c), a line for each with the text's length and hash: every
// file named in <list>, as a message and put into the parts of one that each decoder reads, then <made>
// messages put together at random, the same each time. test.sh runs it as the PC's compiler and as ours made
// it. Each text must be the same whatever the size of the pieces.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/mime_text.h"

#define MOST (96 * 1024)

static uint8_t msg[MOST];
static size_t len;
static uint8_t file[MOST / 2];
static mime_text_t *text;
static int bad;

typedef struct {
    uint32_t hash;
    unsigned long n;
} sum_t;

static void sum(void *arg, const uint8_t *b, size_t n) {
    sum_t *s = arg;
    for (size_t i = 0; i < n; i++)
        s->hash = (s->hash ^ b[i]) * 16777619u;
    s->n += n;
}

static sum_t render(unsigned flags, size_t piece) {
    sum_t s = { 2166136261u, 0 };
    mime_text_init(text, flags, sum, &s);
    for (size_t at = 0; at < len; at += piece)
        mime_text_scan(text, msg + at, len - at < piece ? len - at : piece);
    uint64_t pos, end;
    if (mime_text_start(text, &pos, &end)) {
        for (; pos < end; pos += piece)
            mime_text_body(text, msg + pos, end - pos < piece ? (size_t)(end - pos) : piece);
        mime_text_body_end(text);
    }
    mime_text_list(text);
    return s;
}

static void show(const char *name, int form) {
    printf("%s %d:", name, form);
    for (unsigned flags = 0; flags <= MIME_TEXT_HEADER_ONLY; flags++) {
        sum_t whole = render(flags, 4096), pieces = render(flags, 1 + len % 13);
        printf(" %lu %08lx", whole.n, (unsigned long)whole.hash);
        if (whole.n != pieces.n || whole.hash != pieces.hash) {
            printf(" (in pieces: %lu %08lx)", pieces.n, (unsigned long)pieces.hash);
            bad = 1;
        }
    }
    printf("\n");
}

static void add(const void *b, size_t n) {
    if (n > MOST - len)
        n = MOST - len;
    memcpy(msg + len, b, n);
    len += n;
}

static void adds(const char *s) {
    add(s, strlen(s));
}

// What goes before and after a file's bytes.
static const char *const forms[][2] = {
    { "", "" },
    { "From: a@example.com\r\nSubject: ", "\r\n\r\nbody\r\n" },
    { "Content-Type: ", "\r\n\r\nbody \xe9 \xc3\xa9\r\n" },
    { "Content-Type: text/html; charset=utf-8\r\n\r\n", "" },
    { "Content-Type: text/html\r\nContent-Transfer-Encoding: quoted-printable\r\n\r\n", "" },
    { "Content-Type: text/plain; charset=iso-8859-15\r\nContent-Transfer-Encoding: base64\r\n\r\n", "" },
    { "Content-Type: multipart/mixed; boundary=\"b\"\r\n\r\n--b\r\n\r\ntext\r\n--b\r\nContent-Disposition: attachment; ",
      "\r\n\r\nxx\r\n--b--\r\n" },
};
#define FORMS (int)(sizeof forms / sizeof forms[0])

static uint32_t seed;

static uint32_t rnd(uint32_t below) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed % below;
}

static const char *const words[] = {
    "\r\n", "\n", "\r\n\r\n", " ", "\t", "\r", "--b", "--b--", "--bb", "=", "=20", "=C3=A9", "=\r\n", "=?utf-8?B?w6k=?=",
    "=?iso-8859-1?Q?=E9_x?=", "=?utf-8?Q?=C3?= =?utf-8?Q?=A9?=", "\xc3\xa9", "\xe9", "\xe2\x82\xac", "\x1b[31m", "\xc2\x9b", "text",
    "a longer run of words, as mail has them", "Subject: ", "Date: Sat, 27 Dec 2026 10:00:00 -0800", "Content-Type: text/plain",
    "Content-Type: text/html", "Content-Type: multipart/alternative; boundary=bb", "Content-Type: multipart/mixed; boundary=\"b\"",
    "Content-Type: message/rfc822", "; charset=", "utf-8", "us-ascii", "latin1", "windows-1252", "koi8-r",
    "Content-Transfer-Encoding: base64", "Content-Transfer-Encoding: quoted-printable", "Content-Disposition: attachment; filename=",
    "filename*0*=utf-8''%C3%A9; filename*1=b.txt", "\"a \\\" b.pdf\"", "aGVsbG8gd29ybGQ=", "4oKs", "<p>", "</p>", "<br>", "<li>",
    "<pre>", "</pre>", "<a href=\"https://example.com/?a=1&amp;b=2\">", "</a>", "<style>x{}</style>", "<script>if (a<b) x()</script>",
    "<!-- c -- d -->", "&amp;", "&#8364;", "&#x20ac;", "&eacute;", "&nope;", "&", "<", ">", "<td>", "<table><tr>",
};

static void make(void) {
    len = 0;
    if (rnd(2))
        adds("From: =?utf-8?Q?J=C3=B6rg?= <j@example.com>\r\nContent-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n");
    for (uint32_t n = 20 + rnd(300); n; n--) {
        adds(words[rnd(sizeof words / sizeof words[0])]);
        if (!rnd(4))
            adds("\r\n");
        if (!rnd(40)) {
            uint8_t any = (uint8_t)rnd(256);
            add(&any, 1);
        }
    }
}

int main(int argc, char **argv) {
    if (argc != 3)
        return 2;
    text = malloc(mime_text_size());
    FILE *list = fopen(argv[1], "r");
    if (!text || !list)
        return 2;
    static char name[256];
    while (fgets(name, sizeof name, list)) {
        name[strcspn(name, "\n")] = '\0';
        FILE *f = fopen(name, "rb");
        if (!f) {
            printf("%s: not there\n", name);
            return 2;
        }
        size_t n = fread(file, 1, sizeof file, f);
        fclose(f);
        for (int form = 0; form < FORMS; form++) {
            len = 0;
            adds(forms[form][0]);
            add(file, n);
            adds(forms[form][1]);
            show(name, form);
        }
    }
    fclose(list);
    for (int i = 0, most = atoi(argv[2]); i < most; i++) {
        seed = 2463534242u + (uint32_t)i * 7919u;
        make();
        sprintf(name, "made-%d", i);
        show(name, 0);
    }
    return bad;
}
