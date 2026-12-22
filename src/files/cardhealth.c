// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The dump and the vendor decoders of `sd health` (cardhealth.h). Offsets and widths are those
// of sdmon's src/sdmon.c (github.com/Ognian/sdmon), for the CMD56 argument it uses for each
// vendor: SanDisk industrial 0x00000001, Micron 0x110005FB (Longsys answers 0x00000001 too).

#include "files/cardhealth.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void cardhealth_dump_line(const uint8_t block[CARDHEALTH_BLOCK], unsigned n, char *out, size_t len) {
    char hex[16 * 3 + 1], txt[17];
    for (unsigned i = 0; i < 16; i++) {
        uint8_t c = block[n * 16 + i];
        snprintf(hex + i * 3, 4, "%02x ", c);
        txt[i] = c >= 0x20 && c < 0x7f ? (char)c : '.';
    }
    txt[16] = '\0';
    snprintf(out, len, "%04x: %s |%s|", n * 16, hex, txt);
}

bool cardhealth_blank(const uint8_t block[CARDHEALTH_BLOCK]) {
    bool zero = true, ones = true;
    for (unsigned i = 0; i < CARDHEALTH_BLOCK; i++) {
        zero = zero && block[i] == 0x00;
        ones = ones && block[i] == 0xFF;
    }
    return zero || ones;
}

// --- reading fields --------------------------------------------------------------------------

static uint64_t le(const uint8_t *b, unsigned off, unsigned size) {
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint64_t)b[off + i] << (8 * i);
    return v;
}

static uint64_t be(const uint8_t *b, unsigned off, unsigned size) {
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v = (v << 8) | b[off + i];
    return v;
}

// `size` bytes at `off` as text: printable ASCII as it is, anything else '?', the end's spaces
// and NULs dropped.
static void text_at(const uint8_t *b, unsigned off, unsigned size, char *out) {
    unsigned n = 0;
    for (unsigned i = 0; i < size; i++)
        out[n++] = b[off + i] >= 0x20 && b[off + i] < 0x7f ? (char)b[off + i]
                 : b[off + i] == 0 ? ' ' : '?';
    while (n && out[n - 1] == ' ')
        n--;
    out[n] = '\0';
}

typedef struct {
    cardhealth_line_fn fn;
    void *ctx;
} sink_t;

static void say(const sink_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(const sink_t *s, const char *fmt, ...) {
    char text[CARDHEALTH_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    s->fn(s->ctx, text);
}

#define UNVERIFIED "decoded per sdmon; unverified on this card"

// --- SanDisk industrial (sdmon: CMD56 argument 1, signature 'D' then 'S' or 'W') ---------------

static void sandisk(const uint8_t *b, const sink_t *s) {
    char t[40];
    say(s, "SanDisk layout, " UNVERIFIED);
    text_at(b, 2, 6, t);
    say(s, "  made (YYMMDD):      %s", t);
    // sdmon quotes SanDisk's note: the health status is an estimated percent of the card's
    // rated writes used, in 1% steps, 0x01 meaning 0 to 0.99% and 0x64 meaning 99 to 99.99%.
    say(s, "  health status:      %u (percent used; 1 is under 1%%, 100 is 99%% and more)",
        (unsigned)b[8]);
    say(s, "  feature revision:   0x%02x", (unsigned)b[11]);
    say(s, "  generation:         %u", (unsigned)b[14]);
    say(s, "  power-on count:     %llu", (unsigned long long)be(b, 24, 3));
    text_at(b, 49, 32, t);
    say(s, "  product string:     %s", t);
}

// --- Longsys (sdmon: the same argument 1, signature 0x70 0x58), little endian ------------------

// A value in thousandths or 1/1024 as "n.nn".
static void two_places(char *out, size_t len, uint64_t v, unsigned unit) {
    snprintf(out, len, "%llu.%02llu", (unsigned long long)(v / unit),
             (unsigned long long)((v % unit) * 100 / unit));
}

static void longsys(const uint8_t *b, const sink_t *s) {
    char t[24];
    say(s, "Longsys layout, " UNVERIFIED);
    say(s, "  original bad blocks:  %llu", (unsigned long long)le(b, 16, 4));
    say(s, "  added bad blocks:     %llu", (unsigned long long)le(b, 20, 4));
    say(s, "  replace blocks left: %llu", (unsigned long long)le(b, 32, 4));
    two_places(t, sizeof(t), le(b, 36, 4), 1000);
    say(s, "  wear (cycles):        %s", t);
    say(s, "  remaining life:       %llu%%", (unsigned long long)le(b, 44, 4));
    two_places(t, sizeof(t), le(b, 56, 4), 1024);
    say(s, "  written to NAND (TB): %s", t);
}

// --- Micron (sdmon: CMD56 argument 0x110005FB, signature "ME") ---------------------------------

static void micron(const uint8_t *b, const sink_t *s) {
    say(s, "Micron layout, " UNVERIFIED);
    say(s, "  percentage step utilization: %u", (unsigned)b[7]);
    say(s, "  TLC area utilization:        %u", (unsigned)b[8]);
    say(s, "  SLC area utilization:        %u", (unsigned)b[9]);
}

const char *cardhealth_decode(const uint8_t block[CARDHEALTH_BLOCK], cardhealth_line_fn line,
                              void *ctx) {
    sink_t s = {line, ctx};
    if (block[0] == 0x44 && (block[1] == 0x53 || block[1] == 0x57)) {
        sandisk(block, &s);
        return "SanDisk";
    }
    if (block[0] == 0x70 && block[1] == 0x58) {
        longsys(block, &s);
        return "Longsys";
    }
    if (block[0] == 0x4d && block[1] == 0x45) {
        micron(block, &s);
        return "Micron";
    }
    return NULL;
}

bool cardhealth_parse_arg(const char *text, uint32_t *arg) {
    if (!text)
        return false;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    size_t n = strlen(text);
    if (n < 1 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0')
                   : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10)
                   : c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;
        if (d > 15)
            return false;
        v = v << 4 | d;
    }
    *arg = v;
    return true;
}
