// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// strtod() and strtof(), exact and rounded to even, in place of the library's own (yasos/stdlib.c), which may be off in
// the last bit and knows no hexadecimal, inf or nan. A compiler reads its constants with it.

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// A number in words of 9 decimal digits, the point behind the first BEFORE of them. 780 digits settle any
// rounding: what comes behind them only says whether there is more.
enum { BEFORE = 36, WORDS = BEFORE + 125, DIGITS_KEPT = 780 };

typedef struct {
    uint32_t w[WORDS];
    int first, end;                     // the words that aren't 0
    int more;                           // and something behind the last of them
} big_t;

// Set by strtof(): cut instead of rounded, and the last bit set when something was lost ("to odd"), so that
// rounding once more, to 24 bits, gives what rounding once would have.
static int to_odd;

static void trim(big_t *b) {
    while (b->first < b->end && !b->w[b->first])
        b->first++;
    while (b->end > b->first && !b->w[b->end - 1])
        b->end--;
}

static void times_2(big_t *b, int by) {         // by <= 29
    uint32_t carry = 0;
    for (int i = b->end - 1; i >= b->first; i--) {
        uint64_t v = ((uint64_t)b->w[i] << by) + carry;
        b->w[i] = (uint32_t)(v % 1000000000);
        carry = (uint32_t)(v / 1000000000);
    }
    if (carry)
        b->w[--b->first] = carry;
    trim(b);
}

static void half(big_t *b, int by) {            // by <= 9
    uint32_t carry = 0;
    for (int i = b->first; i < b->end; i++) {
        uint32_t low = b->w[i] & ((1u << by) - 1);
        b->w[i] = (b->w[i] >> by) + carry;
        carry = (1000000000u >> by) * low;
    }
    if (carry && b->end < WORDS)
        b->w[b->end++] = carry;
    else if (carry)
        b->more = 1;
    trim(b);
}

// m * 2^e, m below 2^53 or, when it was rounded up, 2^53 itself.
static double make(uint64_t m, int e) {
    if (m >> 53) {
        m >>= 1;
        e++;
    }
    uint64_t bits;
    if (!m)
        bits = 0;
    else if (e > 971) {
        errno = ERANGE;
        bits = 0x7ffull << 52;
    } else {
        bits = m >> 52 ? (uint64_t)(e + 1075) << 52 | (m & ((1ull << 52) - 1)) : m;
    }
    if (!(bits >> 52))
        errno = ERANGE;
    double v;
    memcpy(&v, &bits, sizeof v);
    return v;
}

static double from_big(big_t *b) {
    int e = 0;
    if (b->first == b->end)
        return 0;
    // To a whole part of 53 bits: 2^53 is 9007199 254740992, two words.
    for (;;) {
        uint64_t whole = 0;
        int high = b->first < BEFORE - 2;
        if (!high)
            whole = (uint64_t)b->w[BEFORE - 2] * 1000000000 + b->w[BEFORE - 1];
        if (high || whole >> 53) {
            int by = high ? 9 : 1;
            half(b, by);
            e += by;
        } else if (!(whole >> 52) && e > -1074) {
            int by = whole >> 23 ? 1 : 29;
            if (e - by < -1074)
                by = e + 1074;
            times_2(b, by);
            e -= by;
        } else if (e < -1074) {
            half(b, 1);
            e++;
        } else {
            uint32_t next = b->end > BEFORE ? b->w[BEFORE] : 0;
            int more = b->more || b->end > BEFORE + 1;
            if (to_odd)
                whole |= next || more;
            else if (next > 500000000 || (next == 500000000 && (more || (whole & 1))))
                whole++;
            return make(whole, e);
        }
    }
}

static int hex_digit(int c) {
    return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
}

// The exponent behind an `e` or a `p`, if there is one.
static const char *exponent(const char *s, int mark, int *e) {
    if ((*s | 32) != mark)
        return s;
    const char *p = s + 1;
    int minus = *p == '-', v = 0;
    if (*p == '-' || *p == '+')
        p++;
    if (!isdigit((unsigned char)*p))
        return s;
    for (; isdigit((unsigned char)*p); p++)
        if (v < 100000)
            v = v * 10 + *p - '0';
    *e += minus ? -v : v;
    return p;
}

static double hexadecimal(const char *s, const char **end) {
    uint64_t m = 0;
    int e = 0, e2 = 0, more = 0, point = 0;
    for (;; s++) {
        int d = hex_digit((unsigned char)*s);
        if (d < 0) {
            if (*s != '.' || point)
                break;
            point = 1;
            continue;
        }
        if (m >> 59) {
            more |= d != 0;
            e += point ? 0 : 4;
        } else {
            m = m << 4 | (unsigned)d;
            e -= point ? 4 : 0;
        }
    }
    *end = exponent(s, 'p', &e2);
    if (!m)
        return 0;
    e += e2;
    while (!(m >> 63)) {                        // the top bit, then down to 53, or fewer when it is tiny
        m <<= 1;
        e--;
    }
    int drop = e + 11 < -1074 ? -1074 - e : 11;
    if (drop > 64)
        drop = 65;
    uint64_t kept = drop > 63 ? 0 : m >> drop;
    uint64_t rest = drop > 64 ? 1 : drop == 64 ? m : m << (64 - drop);
    if (to_odd)
        kept |= rest || more;
    else if (rest > 1ull << 63 || (rest == 1ull << 63 && (more || (kept & 1))))
        kept += drop <= 64;
    return make(kept, e + drop);
}

static double decimal(const char *s, const char **end) {
    static big_t b;
    const char *p = s;
    int e = 0, digits = 0, whole = 0, point = 0;
    // First where the point goes: how many digits stand before it, from the first that isn't 0 on.
    for (; isdigit((unsigned char)*p) || (*p == '.' && !point); p++) {
        if (*p == '.') {
            point = 1;
        } else if (digits || *p != '0') {
            digits++;
            whole += !point;
        } else if (point) {
            whole--;
        }
    }
    *end = exponent(p, 'e', &e);
    if (!digits)
        return 0;
    whole += e;
    if (whole > 310)
        return make(1ull << 52, 2000);
    if (whole < -330) {
        errno = ERANGE;
        return 0;
    }
    memset(&b, 0, sizeof b);
    int place = 9 * BEFORE - whole, kept = 0;   // the digit's, over all the words
    b.first = place / 9;
    for (p = s; digits; p++) {
        if (*p == '.' || (!kept && *p == '0'))
            continue;
        digits--;
        if (kept < DIGITS_KEPT) {
            static const uint32_t UNIT[] = {100000000, 10000000, 1000000, 100000, 10000, 1000, 100, 10, 1};
            b.w[place / 9] += (uint32_t)(*p - '0') * UNIT[place % 9];
            b.end = place / 9 + 1;
            place++;
            kept++;
        } else {
            b.more |= *p != '0';
        }
    }
    trim(&b);
    return from_big(&b);
}

double strtod(const char *text, char **endptr) {
    const char *s = text, *end;
    double v;
    while (isspace((unsigned char)*s))
        s++;
    int minus = *s == '-';
    if (*s == '-' || *s == '+')
        s++;
    int hex = s[0] == '0' && (s[1] | 32) == 'x' &&
              (hex_digit((unsigned char)s[2]) >= 0 || (s[2] == '.' && hex_digit((unsigned char)s[3]) >= 0));
    if (hex) {
        v = hexadecimal(s + 2, &end);
    } else if (isdigit((unsigned char)*s) || (*s == '.' && isdigit((unsigned char)s[1]))) {
        v = decimal(s, &end);
    } else if (!strncasecmp(s, "inf", 3)) {
        uint64_t bits = 0x7ffull << 52;
        memcpy(&v, &bits, sizeof v);
        end = s + (strncasecmp(s, "infinity", 8) ? 3 : 8);
    } else if (!strncasecmp(s, "nan", 3)) {
        uint64_t bits = 0xfffull << 51;
        memcpy(&v, &bits, sizeof v);
        end = s + 3;
    } else {
        v = 0;
        end = text;
        minus = 0;
    }
    if (endptr)
        *endptr = (char *)end;
    return minus ? -v : v;
}

float strtof(const char *text, char **endptr) {
    to_odd = 1;
    double v = strtod(text, endptr);
    to_odd = 0;
    float f = (float)v;
    // Too large, or too small to be held exactly. Without isinf(), which would add to every program.
    if ((f - f != 0 && v - v == 0) || (f < FLT_MIN && f > -FLT_MIN && (double)f != v))
        errno = ERANGE;
    return f;
}

// Here, so that only a program that uses one of them has the rest.
long double strtold(const char *text, char **endptr) { return strtod(text, endptr); }
double atof(const char *text) { return strtod(text, NULL); }
