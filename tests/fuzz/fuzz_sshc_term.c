// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The terminal of an interactive SSH session (src/ssh/sshc_term.c): what a server sends, and what
// is typed.
//
// Input: [split][bytes]. abort() if the output depends on how the input is cut, is longer than
// promised, or holds anything but text and the sequences on the list, which are told here in
// another way: by a table of patterns. Also if the terminal isn't put back after it.

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "ssh/sshc_term.h"

#include "../termsim.h"
#include "fuzz.h"

static void check(bool ok) {
    if (!ok)
        abort();
}

// The length of the sequence at p that a terminal may be sent, or 0.
static size_t allowed(const uint8_t *p, size_t len) {
    if (len < 2)
        return 0;
    if (memchr("78DEM=>", p[1], 7))
        return 2;
    if (p[1] == '(' || p[1] == ')')
        return len > 2 && memchr("0AB", p[2], 3) ? 3 : 0;
    if (p[1] != '[')
        return 0;
    size_t i = 2;
    bool mode = len > 2 && p[2] == '?';
    i += mode;
    size_t from = i;
    while (i < len && ((p[i] >= '0' && p[i] <= '9') || p[i] == ';' || p[i] == ':'))
        i++;
    if (i == len)
        return 0;
    if (mode) {
        if (p[i] != 'h' && p[i] != 'l')
            return 0;
        static const char *const known[] = {"1", "5", "7", "25", "47", "1047", "1048", "1049",
                                            "2004"};
        for (size_t at = from; at <= i; at++) {
            size_t n = 0;
            while (p[at + n] >= '0' && p[at + n] <= '9')
                n++;
            while (n > 1 && p[at] == '0')           // leading zeros
                at++, n--;
            bool ok = false;
            for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); k++)
                ok |= strlen(known[k]) == n && !memcmp(known[k], p + at, n);
            if (!ok)
                return 0;
            at += n;
        }
        return i + 1;
    }
    if ((p[i] == 'h' || p[i] == 'l') && i == from + 1 && p[from] == '4')
        return i + 1;
    if (p[i] == 'J')                                // but not the scrollback
        for (size_t at = from; at < i; at++) {
            unsigned v = 0;
            for (; at < i && p[at] != ';'; at++)
                v = v * 10 + p[at] - '0';
            if (v == 3)
                return 0;
        }
    return memchr("ABCDEFGHIZ`adefJKX@LMPSTbmrsu", p[i], 29) ? i + 1 : 0;
}

static void look(const uint8_t *p, size_t len) {
    while (len) {
        size_t n = 1;
        if (*p == 0x1b)
            check((n = allowed(p, len)) != 0);
        else if (*p < 0x20)
            check(memchr("\a\b\t\n\v\f\r\x0e\x0f", *p, 9) != NULL);
        else if (*p >= 0x80) {                      // whole characters, none of them a control
            n = *p >= 0xf0 ? 4 : *p >= 0xe0 ? 3 : 2;
            check(*p >= 0xc2 && n <= len);
            for (size_t i = 1; i < n; i++)
                check((p[i] & 0xc0) == 0x80);
            check(*p != 0xc2 || p[1] >= 0xa0);
        } else
            check(*p != 0x7f);
        p += n;
        len -= n;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t split = fuzz_byte(&data, &size) + 1u;
    char *whole = malloc(size + SSHC_TERM_EXTRA), *cut = malloc(size + 2 * SSHC_TERM_EXTRA);
    check(whole && cut);
    sshc_term_t t;
    sshc_term_init(&t);
    size_t n = sshc_term_filter(&t, data, size, whole), m = 0;
    check(n <= size + SSHC_TERM_EXTRA);
    look((const uint8_t *)whole, n);
    // Whatever was sent, the terminal is as it was after the reset, and has the modes back after
    // a pause.
    char end[SSHC_TERM_RESET];
    termsim_t sim = {0}, again = {0};
    termsim_feed(&sim, whole, n);
    m = sshc_term_again(&t, end);
    check(m < sizeof(end));
    termsim_feed(&again, end, m);
    check(termsim_same_modes(&sim, &again));
    m = sshc_term_reset(&t, end);
    check(m < sizeof(end));
    termsim_feed(&sim, end, m);
    check(termsim_clean(&sim));
    m = 0;
    bool asked = t.size_asked;
    sshc_term_init(&t);
    for (size_t i = 0; i < size; i += split) {
        size_t len = size - i < split ? size - i : split;
        char *piece = malloc(len + SSHC_TERM_EXTRA);        // its own block: a write past it shows
        check(piece != NULL);
        size_t k = sshc_term_filter(&t, data + i, len, piece);
        check(m + k <= n);
        memcpy(cut + m, piece, k);
        m += k;
        free(piece);
    }
    check(m == n && !memcmp(whole, cut, n) && t.size_asked == asked);
    free(whole);
    free(cut);

    // The same bytes as typing: what isn't the terminal's answer comes out as it went in.
    sshc_size_t s = {0};
    sshc_esc_t e = {0};
    size_t held = 0;
    for (size_t i = 0; i < size; i++) {
        char back[SSHC_SIZE_MAX], keys[2];
        size_t k;
        unsigned rows = 0, cols = 0;
        held++;
        if (sshc_size_feed(&s, (char)data[i], back, &k, &rows, &cols)) {
            check(rows <= 9999 && cols <= 9999);
            held = 0;
        } else {
            check(k <= held && !memcmp(back, data + i + 1 - held, k));
            held -= k;
        }
        check(held == s.len && held < SSHC_SIZE_MAX);
        sshc_esc_feed(&e, (char)data[i], keys, &k);
        check(k <= 2);
    }
    return 0;
}
