// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dns_msg.h"

#include <stdbool.h>
#include <string.h>

#define HEADER      12u
#define LABEL_MAX   63u
#define TYPE_A      1u
#define TYPE_CNAME  5u
#define CLASS_IN    1u
#define JUMPS       16u                     // of a compressed name, and names a CNAME leads through

static unsigned get16(const uint8_t *p) {
    return (unsigned)p[0] << 8 | p[1];
}

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

// "a.example" as labels. Returns their length, or 0.
static size_t labels(uint8_t *out, const char *name) {
    size_t n = strlen(name), at = 0;
    if (n && name[n - 1] == '.')
        n--;
    if (!n || n > DNS_MSG_NAME_MAX)
        return 0;
    for (size_t i = 0; i <= n;) {
        size_t len = 0;
        while (i + len < n && name[i + len] != '.')
            len++;
        if (!len || len > LABEL_MAX)
            return 0;
        out[at++] = (uint8_t)len;
        memcpy(out + at, name + i, len);
        at += len;
        i += len + 1;
    }
    out[at++] = 0;
    return at;
}

size_t dns_msg_query(uint8_t out[DNS_MSG_QUERY_MAX], uint16_t id, const char *name) {
    memset(out, 0, HEADER);
    put16(out, id);
    out[2] = 1;                             // recursion, please
    put16(out + 4, 1);
    size_t n = labels(out + HEADER, name);
    if (!n)
        return 0;
    put16(out + HEADER + n, TYPE_A);
    put16(out + HEADER + n + 2, CLASS_IN);
    return HEADER + n + 4;
}

// The name at `at`: past it, or 0 if it doesn't end in the message.
static size_t skip_name(const uint8_t *m, size_t len, size_t at) {
    while (at < len) {
        unsigned n = m[at];
        if (!n)
            return at + 1;
        if (n >= 0xc0)
            return at + 2 <= len ? at + 2 : 0;
        if (n > LABEL_MAX)
            return 0;
        at += 1 + n;
    }
    return 0;
}

// The label at *at, through pointers. False: none can be read there.
static bool label(const uint8_t *m, size_t len, size_t *at, unsigned *jumps) {
    while (*at < len && m[*at] >= 0xc0) {
        if (*at + 2 > len || ++*jumps > JUMPS)
            return false;
        *at = get16(m + *at) & 0x3fff;
    }
    return *at < len && m[*at] <= LABEL_MAX && *at + 1 + m[*at] <= len;
}

static uint8_t lower(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? (uint8_t)(c + 32) : c;
}

static bool same_name(const uint8_t *m, size_t len, size_t a, size_t b) {
    unsigned jumps = 0;
    for (;;) {
        if (!label(m, len, &a, &jumps) || !label(m, len, &b, &jumps) || m[a] != m[b])
            return false;
        unsigned n = m[a];
        if (!n)
            return true;
        for (unsigned i = 1; i <= n; i++)
            if (lower(m[a + i]) != lower(m[b + i]))
                return false;
        a += 1 + n;
        b += 1 + n;
    }
}

// Is it one a host out there can have?
static bool host(uint32_t a) {
    unsigned first = a >> 24;
    return first && first != 127 && first < 224;
}

dns_msg_t dns_msg_answer(const uint8_t *m, size_t len, uint16_t id, const char *name,
                         uint32_t *address) {
    uint8_t q[DNS_MSG_QUERY_MAX];
    size_t n = dns_msg_query(q, id, name);
    // The question comes back as it was asked, but for the case of its letters.
    if (!n || len < n || get16(m) != id || (m[2] & 0xf8) != 0x80 || get16(m + 4) != 1)
        return DNS_MSG_OTHER;
    for (size_t i = HEADER; i < n; i++)
        if (lower(m[i]) != lower(q[i]))
            return DNS_MSG_OTHER;
    unsigned code = m[3] & 15;
    if (code == 3)
        return DNS_MSG_NONE;
    if (code)
        return DNS_MSG_FAILED;
    size_t want = HEADER;                   // the name whose address it is, as CNAMEs change it
    for (unsigned turn = 0; turn < JUMPS; turn++) {
        size_t at = n, before = want;
        for (unsigned left = get16(m + 6); left; left--) {
            size_t owner = at;
            at = skip_name(m, len, at);
            if (!at || len - at < 10)
                return DNS_MSG_FAILED;      // cut off, or nonsense
            unsigned type = get16(m + at), class = get16(m + at + 2), size = get16(m + at + 8);
            at += 10;
            if (len - at < size)
                return DNS_MSG_FAILED;
            if (class == CLASS_IN && (type == TYPE_A || type == TYPE_CNAME) &&
                same_name(m, len, owner, want)) {
                if (type == TYPE_CNAME) {
                    want = at;
                } else if (size == 4) {
                    *address = (uint32_t)get16(m + at) << 16 | get16(m + at + 2);
                    return host(*address) ? DNS_MSG_FOUND : DNS_MSG_NONE;
                }
            }
            at += size;
        }
        if (want == before)
            break;                          // a CNAME after its target's address: once more
    }
    return m[2] & 2 ? DNS_MSG_FAILED : DNS_MSG_NONE;    // truncated: it may have had one
}
