// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/certchain.h"

#include <stdbool.h>
#include <string.h>

#include "core/heaptag.h"
#include "tls/certbundle.h"

#define PEM_BEGIN_LINE "-----BEGIN CERTIFICATE-----\n"
#define PEM_END_LINE "-----END CERTIFICATE-----\n"
#define PEM_LINE 64                     // base64 characters per line

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t certchain_pem_len(size_t len) {
    size_t chars = (len + 2) / 3 * 4;
    size_t lines = (chars + PEM_LINE - 1) / PEM_LINE;
    return strlen(PEM_BEGIN_LINE) + chars + lines + strlen(PEM_END_LINE);
}

size_t certchain_pem(const uint8_t *der, size_t len, char *out, size_t cap) {
    if (!len || certchain_pem_len(len) > cap)
        return 0;
    size_t o = 0, col = 0;
    memcpy(out, PEM_BEGIN_LINE, strlen(PEM_BEGIN_LINE));
    o += strlen(PEM_BEGIN_LINE);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)der[i] << 16;
        if (i + 1 < len)
            v |= (uint32_t)der[i + 1] << 8;
        if (i + 2 < len)
            v |= der[i + 2];
        char q[4] = {b64[v >> 18 & 63], b64[v >> 12 & 63], i + 1 < len ? b64[v >> 6 & 63] : '=',
                     i + 2 < len ? b64[v & 63] : '='};
        for (int k = 0; k < 4; k++) {
            out[o++] = q[k];
            if (++col == PEM_LINE) {
                out[o++] = '\n';
                col = 0;
            }
        }
    }
    if (col)
        out[o++] = '\n';
    memcpy(out + o, PEM_END_LINE, strlen(PEM_END_LINE));
    o += strlen(PEM_END_LINE);
    return o;
}

void certchain_comment(const char *text, char *out) {
    size_t o = 0;
    for (const char *p = text; *p && o < CERTCHAIN_COMMENT_MAX; p++) {
        unsigned char c = (unsigned char)*p;
        char k = c >= 0x20 && c <= 0x7e ? (char)c : '?';
        if (k == '-' && o && out[o - 1] == '-')
            k = ' ';                    // no "--", so never "-----BEGIN ..."
        out[o++] = k;
    }
    out[o] = '\0';
}

static bool has_pem_block(const uint8_t *file, size_t len) {
    static const char marker[] = "-----BEGIN ";
    size_t n = strlen(marker);
    for (size_t i = 0; i + n <= len; i++)
        if (!memcmp(file + i, marker, n))
            return true;
    return false;
}

// Parse `file` into a new DER buffer (to release); 0 certificates with *why set if it doesn't.
static uint8_t *parse(const uint8_t *file, size_t len, certbundle_cert_t *certs, size_t *count,
                      const char **why) {
    *count = 0;
    // Bulk (docs/design/psram.md §5): public certificates, compared and copied out (into the new
    // file's buffer, which is internal) on core 0's main loop; never a file's buffer (§3.2). A
    // fallback takes SRAM as the plain allocation before did (heap_alloc_bulk_unreserved(): no
    // reserve kept, no pressure raised).
    uint8_t *der = heap_alloc_bulk_unreserved(HEAP_CERTS, len ? len : 1);
    if (!der) {
        *why = "out of memory";
        return NULL;
    }
    *count = certbundle_parse(file, len, der, len, certs, CERTBUNDLE_MAX_CERTS, why);
    if (!*count) {
        heap_release(HEAP_CERTS, der);
        return NULL;
    }
    return der;
}

static bool put(uint8_t *out, size_t cap, size_t *o, const void *src, size_t n) {
    if (n > cap - *o)
        return false;
    memcpy(out + *o, src, n);
    *o += n;
    return true;
}

static bool put_pem(uint8_t *out, size_t cap, size_t *o, const uint8_t *der, size_t len) {
    size_t n = certchain_pem(der, len, (char *)out + *o, cap - *o);
    *o += n;
    return n > 0;
}

// The result holds exactly the `old_count` old certificates (in old_der) and then `der`.
static bool check_result(const uint8_t *file, size_t len, const uint8_t *old_der,
                         const certbundle_cert_t *old_certs, size_t old_count,
                         const uint8_t *der, size_t der_len) {
    static certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
    size_t count;
    const char *why = NULL;
    uint8_t *got = parse(file, len, certs, &count, &why);
    bool ok = got && count == old_count + 1;
    for (size_t i = 0; ok && i < old_count; i++)
        ok = certs[i].len == old_certs[i].len &&
             !memcmp(got + certs[i].off, old_der + old_certs[i].off, certs[i].len);
    ok = ok && certs[old_count].len == der_len && !memcmp(got + certs[old_count].off, der, der_len);
    heap_release(HEAP_CERTS, got);
    return ok;
}

size_t certchain_append_cap(const uint8_t *old, size_t old_len, size_t der_len) {
    size_t need = CERTCHAIN_COMMENT_MAX + 3 + certchain_pem_len(der_len);   // "# ", line, "\n"
    if (old_len && has_pem_block(old, old_len)) {
        need += old_len + 1;            // copied as it is, and a newline if it lacks one
    } else if (old_len) {
        // DER: each certificate is written again as PEM (about 1.37 times, plus its lines).
        static certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
        size_t count = 0;
        const char *why = NULL;
        uint8_t *d = parse(old, old_len, certs, &count, &why);
        if (!d)
            return CERTCHAIN_FILE_MAX;  // certchain_append() will say what's wrong
        for (size_t i = 0; i < count; i++)
            need += certchain_pem_len(certs[i].len);
        heap_release(HEAP_CERTS, d);
    }
    return need < CERTCHAIN_FILE_MAX ? need : CERTCHAIN_FILE_MAX;
}

size_t certchain_append(const uint8_t *old, size_t old_len, const uint8_t *der, size_t der_len,
                        const char *comment, uint8_t *out, size_t cap, const char **why) {
    *why = NULL;
    if (cap > CERTCHAIN_FILE_MAX)
        cap = CERTCHAIN_FILE_MAX;
    if (!der_len) {
        *why = "no certificate to add";
        return 0;
    }
    static certbundle_cert_t old_certs[CERTBUNDLE_MAX_CERTS];
    size_t old_count = 0;
    uint8_t *old_der = NULL;
    if (old_len) {
        old_der = parse(old, old_len, old_certs, &old_count, why);
        if (!old_der)
            return 0;                   // *why: the file doesn't parse, or no memory
    }
    size_t o = 0;
    bool ok = true;
    for (size_t i = 0; i < old_count; i++)
        if (old_certs[i].len == der_len && !memcmp(old_der + old_certs[i].off, der, der_len)) {
            *why = "already in the file";
            ok = false;
        }
    if (ok && old_count >= CERTBUNDLE_MAX_CERTS) {
        *why = "the file already holds the most certificates it can (32)";
        ok = false;
    }
    if (ok && old_len && has_pem_block(old, old_len)) {
        ok = put(out, cap, &o, old, old_len);
        if (ok && old[old_len - 1] != '\n')
            ok = put(out, cap, &o, "\n", 1);
    } else {
        for (size_t i = 0; ok && i < old_count; i++)
            ok = put_pem(out, cap, &o, old_der + old_certs[i].off, old_certs[i].len);
    }
    char line[CERTCHAIN_COMMENT_MAX + 1];
    certchain_comment(comment ? comment : "", line);
    ok = ok && put(out, cap, &o, "# ", 2) && put(out, cap, &o, line, strlen(line)) &&
         put(out, cap, &o, "\n", 1) && put_pem(out, cap, &o, der, der_len);
    if (!ok && !*why)
        *why = cap >= CERTCHAIN_FILE_MAX ? "the file would be larger than 64 KB"
                                         : "no room for the new file (certchain_append_cap())";
    if (ok && !check_result(out, o, old_der, old_certs, old_count, der, der_len)) {
        *why = "the new file doesn't read back as the old certificates plus the new one";
        ok = false;
    }
    heap_release(HEAP_CERTS, old_der);
    return ok ? o : 0;
}
