// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The digits of a double for printf(), exact and rounded to even, in place of the library's own, which
// work with doubles and are off in their last places (yasos/stdio.c, ofloat()).

#include <stdint.h>
#include <string.h>

#include "fmt_float.h"

// The whole number, 9 decimal digits to a word: at most 309 before the point and 1074 behind it. One word more
// in front takes the carry of a rounding.
enum { BEFORE = 36, BEHIND = 120, WORDS = BEFORE + BEHIND, DIGITS = 9 * WORDS, POINT = 9 * BEFORE };

static void expand(uint32_t w[WORDS], uint64_t m, int shift) {
    memset(w, 0, WORDS * sizeof *w);
    w[BEFORE - 1] = (uint32_t)(m % 1000000000);
    w[BEFORE - 2] = (uint32_t)(m / 1000000000);
    int first = BEFORE - 2, end = BEFORE;
    while (shift > 0) {
        int by = shift < 29 ? shift : 29;
        uint32_t carry = 0;
        for (int i = BEFORE - 1; i >= first; i--) {
            uint64_t v = ((uint64_t)w[i] << by) + carry;
            w[i] = (uint32_t)(v % 1000000000);
            carry = (uint32_t)(v / 1000000000);
        }
        if (carry)
            w[--first] = carry;
        shift -= by;
    }
    while (shift < 0) {
        int by = -shift < 9 ? -shift : 9;       // 10^9 can be halved 9 times
        uint32_t carry = 0;
        for (int i = first; i < end; i++) {
            uint32_t low = w[i] & ((1u << by) - 1);
            w[i] = (w[i] >> by) + carry;
            carry = (1000000000u >> by) * low;
        }
        if (carry)
            w[end++] = carry;
        shift += by;
    }
}

void fmt_float(char out[FMT_FLOAT_ROOM], double value, int precision, char kind, int alt, int upper) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    int e = (int)(bits >> 52 & 0x7ff);
    uint64_t m = (bits & ((1ull << 52) - 1)) | (e ? 1ull << 52 : 0);
    uint32_t w[WORDS];
    char d[DIGITS];
    expand(w, m, (e ? e : 1) - 1075);
    for (int i = 0; i < WORDS; i++)
        for (int k = 8; k >= 0; k--, w[i] /= 10)
            d[9 * i + k] = (char)('0' + w[i] % 10);

    if (precision > FMT_FLOAT_PRECISION)
        precision = FMT_FLOAT_PRECISION;
    if (kind == 'g' && !precision)
        precision = 1;
    int first = 0;                              // the first digit that isn't 0
    while (m && d[first] == '0')
        first++;
    if (!m)
        first = POINT - 1;
    // The digits kept end before this one.
    int cut = kind == 'f' ? POINT + precision : first + precision + (kind == 'e');
    if (cut < DIGITS) {
        int half = d[cut] - '5', more = 0;
        for (int i = cut + 1; !more && i < DIGITS; i++)
            more = d[i] != '0';
        if (half > 0 || (!half && (more || (d[cut - 1] & 1)))) {
            int i = cut - 1;
            while (d[i] == '9')
                d[i--] = '0';
            d[i]++;
            if (i < first)
                first = i;
        }
    }
    int exponent = POINT - 1 - first;
    if (kind == 'g') {
        kind = exponent < -4 || exponent >= precision ? 'e' : 'f';
        precision = kind == 'e' ? precision - 1 : precision - 1 - exponent;
        if (!alt) {                             // no zeros at the end
            int unit = kind == 'e' ? first : POINT - 1;
            while (precision && (unit + precision >= DIGITS || d[unit + precision] == '0'))
                precision--;
        }
    }
    int at = kind == 'e' ? first : first < POINT ? first : POINT - 1;
    int unit = kind == 'e' ? first : POINT - 1;
    for (; at <= unit; at++)
        *out++ = d[at];
    if (precision || alt)
        *out++ = '.';
    for (int i = 0; i < precision; i++, at++)
        *out++ = at < DIGITS ? d[at] : '0';
    if (kind == 'e') {
        *out++ = upper ? 'E' : 'e';
        *out++ = exponent < 0 ? '-' : '+';
        if (exponent < 0)
            exponent = -exponent;
        if (exponent > 99)
            *out++ = (char)('0' + exponent / 100);
        *out++ = (char)('0' + exponent / 10 % 10);
        *out++ = (char)('0' + exponent % 10);
    }
    *out = '\0';
}
