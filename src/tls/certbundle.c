// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/certbundle.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"         // config_base64_decode()
#include "core/heaptag.h"

#define PEM_BEGIN "-----BEGIN "
#define PEM_CERT_BEGIN "-----BEGIN CERTIFICATE-----"
#define PEM_CERT_END "-----END CERTIFICATE-----"

static const uint8_t *find(const uint8_t *hay, size_t len, const char *needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= len; i++)
        if (hay[i] == (uint8_t)needle[0] && !memcmp(hay + i, needle, n))
            return hay + i;
    return NULL;
}

// Length of the DER SEQUENCE at p (tag, length, contents), or 0 if it isn't one or doesn't fit.
static size_t der_sequence_len(const uint8_t *p, size_t avail) {
    if (avail < 2 || p[0] != 0x30)
        return 0;
    size_t hdr = 2, len = p[1];
    if (len & 0x80) {
        size_t n = len & 0x7f;
        if (n == 0 || n > 3 || avail < 2 + n)
            return 0;
        len = 0;
        for (size_t i = 0; i < n; i++)
            len = len << 8 | p[2 + i];
        hdr += n;
    }
    return hdr + len <= avail ? hdr + len : 0;
}

static size_t parse_der(const uint8_t *file, size_t len, uint8_t *out, size_t out_cap,
                        certbundle_cert_t *certs, size_t max, const char **why) {
    size_t off = 0, count = 0;
    while (off < len) {
        size_t n = der_sequence_len(file + off, len - off);
        if (!n) {
            *why = "not a certificate (bad DER)";
            return 0;
        }
        if (count == max) {
            *why = "too many certificates";
            return 0;
        }
        if (off + n > out_cap) {
            *why = "output buffer too small";
            return 0;
        }
        if (out != file)                    // in place: already there
            memcpy(out + off, file + off, n);
        certs[count].off = off;
        certs[count++].len = n;
        off += n;
    }
    return count;
}

// `b64`: room for a block's base64 without whitespace; NULL: in place (out == file, which is
// then written to): each block's base64 is gathered at its own start, and its DER written at
// out_len, which is always behind it (DER is shorter than the PEM it came from), as the decoder
// writes 3 bytes only after reading the 4 they come from.
static size_t parse_pem(const uint8_t *file, size_t len, uint8_t *out, size_t out_cap, char *b64,
                        certbundle_cert_t *certs, size_t max, const char **why) {
    size_t count = 0, out_len = 0;
    const uint8_t *p = file, *end = file + len;
    for (;;) {
        const uint8_t *begin = find(p, (size_t)(end - p), PEM_BEGIN);
        if (!begin)
            break;
        size_t avail = (size_t)(end - begin);
        if (avail < strlen(PEM_CERT_BEGIN) ||
            memcmp(begin, PEM_CERT_BEGIN, strlen(PEM_CERT_BEGIN))) {
            *why = "the file holds a PEM block that isn't a certificate";
            count = 0;
            break;
        }
        const uint8_t *body = begin + strlen(PEM_CERT_BEGIN);
        const uint8_t *stop = find(body, (size_t)(end - body), PEM_CERT_END);
        if (!stop) {
            *why = "unterminated certificate block";
            count = 0;
            break;
        }
        if (count == max) {
            *why = "too many certificates";
            count = 0;
            break;
        }
        char *to = b64 ? b64 : (char *)out + (body - file);   // in place: over the block
        size_t n = 0;
        for (const uint8_t *q = body; q < stop; q++)
            if (*q != '\n' && *q != '\r' && *q != ' ' && *q != '\t')
                to[n++] = (char)*q;
        const char *b = to;
        int der = config_base64_decode(b, n, out + out_len, out_cap - out_len);
        if (der <= 0 || der_sequence_len(out + out_len, (size_t)der) != (size_t)der) {
            *why = "a certificate block isn't valid base64 DER";
            count = 0;
            break;
        }
        certs[count].off = out_len;
        certs[count++].len = (size_t)der;
        out_len += (size_t)der;
        p = stop + strlen(PEM_CERT_END);
    }
    if (count == 0 && !*why)
        *why = "no certificates in the file";
    return count;
}

size_t certbundle_parse(const uint8_t *file, size_t len, uint8_t *out, size_t out_cap,
                        certbundle_cert_t *certs, size_t max, const char **why) {
    *why = NULL;
    if (len == 0) {
        *why = "the file is empty";
        return 0;
    }
    if (find(file, len, PEM_BEGIN)) {
        // Bulk (docs/design/psram.md §5): the base64 of public certificates, decoded from on core
        // 0's main loop; never a file's buffer (§3.2). A fallback takes SRAM as the plain
        // allocation before did (heap_alloc_bulk_unreserved(): no reserve kept, no pressure
        // raised).
        char *b64 = heap_alloc_bulk_unreserved(HEAP_CERTS, len);
        if (!b64) {
            *why = "out of memory";
            return 0;
        }
        size_t n = parse_pem(file, len, out, out_cap, b64, certs, max, why);
        heap_release(HEAP_CERTS, b64);
        return n;
    }
    return parse_der(file, len, out, out_cap, certs, max, why);
}

size_t certbundle_parse_in_place(uint8_t *buf, size_t len, certbundle_cert_t *certs, size_t max,
                                 const char **why) {
    *why = NULL;
    if (len == 0) {
        *why = "the file is empty";
        return 0;
    }
    if (find(buf, len, PEM_BEGIN))
        return parse_pem(buf, len, buf, len, NULL, certs, max, why);
    return parse_der(buf, len, buf, len, certs, max, why);
}
