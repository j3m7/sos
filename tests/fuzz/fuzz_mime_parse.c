// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_parse.c over any bytes as a stored message (anyone can send mail). The first
// four bytes size the pieces, the rest is the message. It is walked whole and in those pieces
// (cycling through 1 to 256 bytes): the two give the same parts, in the same order. For every
// part: its strings are terminated in their fields, its body lies within the input and starts
// before it ends, its depth is at most MIME_DEPTH_MAX, and a container holds the bodies of the
// parts reported inside it; the message itself (depth 0, no number) comes last, once. The
// number of parts is bounded by the input's lines: a part takes a boundary line of 3 bytes or
// more, and gives at most two reports (a message/rfc822 part and its body).

#include <stdlib.h>
#include <string.h>

#include "proto/mime.h"

#include "fuzz.h"

#define MUST(x) do { if (!(x)) abort(); } while (0)

#define KEEP_MAX 4096           // parts kept for the container check

typedef struct {
    uint64_t hash;
    size_t calls, messages;     // messages: reports at depth 0
    uint8_t last_depth;
    size_t len;
    bool keep;                  // fill parts[] and check them
    size_t kept;
    struct {
        uint64_t start, end;
        uint8_t depth;
    } parts[KEEP_MAX];
} run_t;

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 1099511628211u;
    return h;
}

static void check_str(const char *s, size_t cap) {
    MUST(memchr(s, '\0', cap) != NULL);
}

static void on_part(void *arg, const mime_part_t *p) {
    run_t *r = arg;
    r->calls++;
    MUST(r->messages == 0);                 // nothing after the message
    r->messages += p->depth == 0;
    r->last_depth = p->depth;
    check_str(p->num, sizeof(p->num));
    check_str(p->type, sizeof(p->type));
    check_str(p->charset, sizeof(p->charset));
    check_str(p->name, sizeof(p->name));
    MUST(p->body_start <= p->body_end && p->body_end <= r->len);
    MUST(p->depth <= MIME_DEPTH_MAX);
    MUST((p->depth == 0) == (p->num[0] == '\0'));
    MUST(p->type[0]);
    uint64_t h = r->hash;
    h = fnv(h, p->num, strlen(p->num) + 1);
    h = fnv(h, p->type, strlen(p->type) + 1);
    h = fnv(h, p->charset, strlen(p->charset) + 1);
    h = fnv(h, p->name, strlen(p->name) + 1);
    uint8_t flags[5] = {(uint8_t)p->cte, p->attachment, p->multipart, p->opaque, p->depth};
    h = fnv(h, flags, sizeof(flags));
    h = fnv(h, &p->body_start, sizeof(p->body_start));
    r->hash = fnv(h, &p->body_end, sizeof(p->body_end));
    if (!r->keep || r->kept == KEEP_MAX)
        return;
    // A container (or the message) holds the parts just before it that are deeper.
    if (p->multipart || p->depth == 0) {
        for (size_t j = r->kept; j > 0 && r->parts[j - 1].depth > p->depth; j--)
            MUST(r->parts[j - 1].start >= p->body_start && r->parts[j - 1].end <= p->body_end);
    }
    r->parts[r->kept].start = p->body_start;
    r->parts[r->kept].end = p->body_end;
    r->parts[r->kept].depth = p->depth;
    r->kept++;
}

static mime_parse_t *walker;
static run_t whole, pieces;

static void run(run_t *r, const uint8_t *msg, size_t len, const uint8_t *sizes, bool keep) {
    r->hash = 14695981039346656037u;
    r->calls = r->kept = r->messages = 0;
    r->len = len;
    r->keep = keep;
    mime_parse_init(walker, on_part, r);
    if (!sizes) {
        mime_parse_feed(walker, msg, len);
    } else {
        for (size_t at = 0, k = 0; at < len; k++) {
            size_t n = 1 + (size_t)sizes[k % 4];
            if (n > len - at)
                n = len - at;
            mime_parse_feed(walker, msg + at, n);
            at += n;
        }
    }
    mime_parse_end(walker);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!walker) {
        walker = malloc(mime_parse_size());
        MUST(walker);
    }
    if (size < 4)
        return 0;
    const uint8_t *msg = data + 4;
    size_t len = size - 4;
    run(&whole, msg, len, NULL, true);
    MUST(whole.calls >= 1);
    MUST(whole.calls <= 2 * (len / 3 + 1) + 2);
    MUST(whole.messages == 1 && whole.last_depth == 0);
    run(&pieces, msg, len, data, false);
    MUST(pieces.calls == whole.calls && pieces.hash == whole.hash);
    return 0;
}
