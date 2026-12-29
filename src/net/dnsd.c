// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dnsd.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define HEADER      12u
#define NAME_MAX    255u                    // with the lengths of its labels and the end
#define TYPE_A      1u
#define TYPE_PTR    12u
#define CLASS_IN    1u
enum { OK = 0, FORMERR = 1, NXDOMAIN = 3, NOTIMP = 4, REFUSED = 5 };

static unsigned get16(const uint8_t *p) {
    return (unsigned)p[0] << 8 | p[1];
}

static uint8_t *put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
    return p + 2;
}

// Does the text end in .end, or is it that? *n: the length of what is before.
static bool ends_in(const char *text, size_t *n, const char *end) {
    size_t e = strlen(end);
    if (*n < e || strncasecmp(text + *n - e, end, e) || (*n > e && text[*n - e - 1] != '.'))
        return false;
    *n -= *n > e ? e + 1 : e;
    return true;
}

// The question's name as text; "" for the root. A byte that no name here has becomes '?', so that a dot or
// an end inside a label doesn't make another name of it. Returns its length in m; 0: not a name.
static size_t name_text(const uint8_t *m, size_t len, char out[NAME_MAX + 1], size_t *n) {
    size_t at = 0, to = 0;
    for (;;) {
        if (at >= len || m[at] > 63)        // no pointers: there is nothing before the question
            return 0;
        size_t label = m[at++];
        if (!label)
            break;
        if (at + label >= len || at + label >= NAME_MAX)
            return 0;
        if (to)
            out[to++] = '.';
        for (size_t i = 0; i < label; i++) {
            uint8_t c = m[at + i];
            out[to++] = c > ' ' && c < 127 && c != '.' ? (char)c : '?';
        }
        at += label;
    }
    out[to] = '\0';
    *n = to;
    return at;
}

// "10.4.168.192", all n bytes of it.
static bool backwards(const char *t, size_t n, uint32_t *address) {
    uint32_t a = 0;
    size_t at = 0;
    for (unsigned part = 0; part < 4; part++) {
        unsigned v = 0;
        size_t from = at;
        while (at < n && t[at] >= '0' && t[at] <= '9' && at - from < 3)
            v = v * 10 + (unsigned)(t[at++] - '0');
        if (at == from || v > 255 || (at - from > 1 && t[from] == '0'))
            return false;
        a |= (uint32_t)v << (8 * part);
        if (part < 3) {
            if (at >= n || t[at] != '.')
                return false;
            at++;
        }
    }
    *address = a;
    return at == n;
}

uint32_t dnsd_lookup(const dhcpd_t *d, uint32_t now_s, const char *name, size_t n, bool bare) {
    return ends_in(name, &n, d->zone) || bare ? dhcpd_address(d, now_s, name, n) : 0;
}

static size_t only_header(const uint8_t *m, unsigned code, uint8_t *out) {
    memset(out, 0, HEADER);
    memcpy(out, m, 2);
    out[2] = (uint8_t)(0x80 | (m[2] & 0x79));   // an answer; its kind and "recursion, please" come back
    out[3] = (uint8_t)code;
    return HEADER;
}

bool dnsd_refused(const uint8_t *answer) {
    return (answer[3] & 15) == REFUSED;
}

size_t dnsd_answer(const dhcpd_t *d, uint32_t now_s, const uint8_t *m, size_t len, uint8_t out[DNSD_ANSWER]) {
    if (len < HEADER || (m[2] & 0x80))      // never an answer to an answer
        return 0;
    if (m[2] & 0x78)
        return only_header(m, NOTIMP, out);
    char name[NAME_MAX + 1];
    size_t n = 0, size = name_text(m + HEADER, len - HEADER, name, &n);
    if (get16(m + 4) != 1 || !size || len - HEADER - size < 4)
        return only_header(m, FORMERR, out);
    unsigned type = get16(m + HEADER + size), class = get16(m + HEADER + size + 2);

    unsigned code = REFUSED;
    uint32_t address = 0;                   // to give
    const char *host = NULL;
    size_t host_n = n;
    uint32_t about;
    if (class != CLASS_IN) {
        // not a question about addresses
    } else if (ends_in(name, &host_n, d->zone)) {
        address = host_n ? dhcpd_address(d, now_s, name, host_n) : 0;
        code = address || !host_n ? OK : NXDOMAIN;
    } else if ((address = dhcpd_address(d, now_s, name, n)) != 0) {
        code = OK;
    } else if (host_n = n, ends_in(name, &host_n, "in-addr.arpa") && backwards(name, host_n, &about) &&
               !((about ^ d->self) & (~UINT32_C(0) << (32 - d->prefix)))) {
        host = dhcpd_name(d, now_s, about);
        code = host ? OK : NXDOMAIN;
    }

    only_header(m, code, out);
    put16(out + 4, 1);
    memcpy(out + HEADER, m + HEADER, size + 4);
    uint8_t *p = out + HEADER + size + 4;
    if (code != REFUSED)
        out[2] |= 4;                        // authoritative
    if ((address && type == TYPE_A) || (host && type == TYPE_PTR)) {
        put16(out + 6, 1);
        p = put16(p, 0xc000 | HEADER);      // the name asked about
        p = put16(p, type);
        p = put16(p, CLASS_IN);
        p = put16(p, 0);
        p = put16(p, DNSD_TTL_S);
        if (address) {
            p = put16(p, 4);
            p = put16(p, address >> 16);
            p = put16(p, address & 0xffff);
        } else {
            char full[DHCPD_NAME_MAX + 1 + DHCPD_ZONE_MAX + 1];
            size_t all = (size_t)snprintf(full, sizeof(full), "%s.%s", host, d->zone);
            p = put16(p, (unsigned)all + 2);
            for (const char *l = full; *l;) {
                size_t k = strcspn(l, ".");
                *p++ = (uint8_t)k;
                memcpy(p, l, k);
                p += k;
                l += k + (l[k] == '.');
            }
            *p++ = 0;
        }
    }
    return (size_t)(p - out);
}
