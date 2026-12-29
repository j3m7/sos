// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keyfile.h. The DER is RFC 5915's ECPrivateKey, RFC 5208's PrivateKeyInfo around one, and
// RFC 5480's SubjectPublicKeyInfo.

#include "core/keyfile.h"

#include <string.h>

static const uint8_t EC_KEY[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01};     // id-ecPublicKey
static const uint8_t CURVE[] = {0x2b, 0x81, 0x04, 0x00, 0x0a};                  // secp256k1

// --- DER -----------------------------------------------------------------------------------------

typedef struct {
    const uint8_t *p;
    size_t left;
} der_t;

// The next element, which must have this tag and lie whole in `d`: its contents, and `d` goes past it.
static bool take(der_t *d, uint8_t tag, der_t *in) {
    if (d->left < 2 || d->p[0] != tag)
        return false;
    size_t len = d->p[1], head = 2;
    if (len & 0x80) {                   // one or two bytes of length, in the shortest form
        size_t n = len & 0x7f;
        if (n < 1 || n > 2 || d->left < 2 + n)
            return false;
        len = n == 1 ? d->p[2] : (size_t)d->p[2] << 8 | d->p[3];
        if (len < (n == 1 ? 0x80u : 0x100u))
            return false;
        head += n;
    }
    if (len > d->left - head)
        return false;
    *in = (der_t){d->p + head, len};
    d->p += head + len;
    d->left -= head + len;
    return true;
}

static bool is(const der_t *d, const uint8_t *what, size_t len) {
    return d->left == len && !memcmp(d->p, what, len);
}

static bool version(der_t *d, uint8_t want) {
    der_t v;
    return take(d, 0x02, &v) && is(&v, &want, 1);
}

// What names the curve: its OID. Parameters written out are another curve's as far as we go.
static keyfile_result_t curve(der_t *d) {
    der_t oid;
    if (take(d, 0x06, &oid))
        return is(&oid, CURVE, sizeof(CURVE)) ? KEYFILE_OK : KEYFILE_CURVE;
    return take(d, 0x30, &oid) ? KEYFILE_CURVE : KEYFILE_BAD;
}

// AlgorithmIdentifier: an elliptic curve key, of our curve.
static keyfile_result_t algorithm(der_t *d) {
    der_t alg, oid;
    if (!take(d, 0x30, &alg) || !take(&alg, 0x06, &oid))
        return KEYFILE_BAD;
    if (!is(&oid, EC_KEY, sizeof(EC_KEY)))
        return KEYFILE_CURVE;
    keyfile_result_t r = curve(&alg);
    return r == KEYFILE_OK && alg.left ? KEYFILE_BAD : r;
}

static keyfile_result_t point(der_t *d, keyfile_t *out) {
    der_t bits;
    if (!take(d, 0x03, &bits) || bits.left < 2 || bits.p[0])
        return KEYFILE_BAD;
    if (bits.left == 34 && (bits.p[1] == 2 || bits.p[1] == 3))
        return KEYFILE_COMPRESSED;
    if (bits.left != 66 || bits.p[1] != 4)
        return KEYFILE_BAD;
    memcpy(out->pub, bits.p + 2, 64);
    out->has_public = true;
    return KEYFILE_OK;
}

// ECPrivateKey. In a PKCS#8 file the curve is named outside, and may be left out here.
static keyfile_result_t ec_private(der_t d, bool named, keyfile_t *out) {
    der_t seq, num, part;
    if (!take(&d, 0x30, &seq) || d.left || !version(&seq, 1) || !take(&seq, 0x04, &num))
        return KEYFILE_BAD;
    if (take(&seq, 0xa0, &part)) {
        keyfile_result_t r = curve(&part);
        if (r != KEYFILE_OK || part.left)
            return r != KEYFILE_OK ? r : KEYFILE_BAD;
    } else if (!named) {
        return seq.left && *seq.p != 0xa1 ? KEYFILE_BAD : KEYFILE_CURVE;
    }
    if (num.left != 32)
        return KEYFILE_BAD;
    memcpy(out->priv, num.p, 32);
    out->has_private = true;
    if (!seq.left)
        return KEYFILE_OK;
    if (!take(&seq, 0xa1, &part) || seq.left)
        return KEYFILE_BAD;
    keyfile_result_t r = point(&part, out);
    return r == KEYFILE_OK && part.left ? KEYFILE_BAD : r;
}

static keyfile_result_t pkcs8(der_t d, keyfile_t *out) {
    der_t seq, key;
    if (!take(&d, 0x30, &seq) || d.left || !version(&seq, 0))
        return KEYFILE_BAD;
    keyfile_result_t r = algorithm(&seq);
    if (r != KEYFILE_OK)
        return r;
    return take(&seq, 0x04, &key) && !seq.left ? ec_private(key, true, out) : KEYFILE_BAD;
}

static keyfile_result_t spki(der_t d, keyfile_t *out) {
    der_t seq;
    if (!take(&d, 0x30, &seq) || d.left)
        return KEYFILE_BAD;
    keyfile_result_t r = algorithm(&seq);
    if (r == KEYFILE_OK)
        r = point(&seq, out);
    return r == KEYFILE_OK && seq.left ? KEYFILE_BAD : r;
}

// --- PEM -----------------------------------------------------------------------------------------

// The line at *at, without its end (LF, CR LF) and the blanks before that. False: no more.
static bool line_at(const uint8_t *text, size_t len, size_t *at, const uint8_t **line, size_t *n) {
    if (*at >= len)
        return false;
    *line = text + *at;
    const uint8_t *end = memchr(*line, '\n', len - *at);
    *n = end ? (size_t)(end - *line) : len - *at;
    *at += *n + (end != NULL);
    while (*n && ((*line)[*n - 1] == '\r' || (*line)[*n - 1] == ' ' || (*line)[*n - 1] == '\t'))
        (*n)--;
    return true;
}

// "-----BEGIN <label>-----" or END: is it that, and of which label?
static bool marker(const uint8_t *line, size_t n, const char *kind, const uint8_t **label, size_t *len) {
    size_t k = strlen(kind);
    if (n < k + 5 || memcmp(line, kind, k) != 0 || memcmp(line + n - 5, "-----", 5) != 0)
        return false;
    *label = line + k;
    *len = n - k - 5;
    return true;
}
#define BEGIN "-----BEGIN "
#define END   "-----END "

static bool label_is(const uint8_t *label, size_t len, const char *want) {
    return len == strlen(want) && !memcmp(label, want, len);
}

static int digit(uint8_t c) {
    return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26
         : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
}

// The base64 lines from *at up to this label's END, decoded into text[0..]: never ahead of what is
// read, as four characters give three bytes. A header line ("Proc-Type: 4,ENCRYPTED") is told apart by
// its colon.
static keyfile_result_t body(uint8_t *text, size_t len, size_t *at, const char *want, size_t *got) {
    const uint8_t *line, *label;
    size_t n, k;
    uint32_t bits = 0;
    unsigned have = 0, pads = 0;
    *got = 0;
    while (line_at(text, len, at, &line, &n)) {
        if (marker(line, n, END, &label, &k))
            return label_is(label, k, want) && (have + pads) % 4 == 0 ? KEYFILE_OK : KEYFILE_BAD;
        if (memchr(line, ':', n))
            return n > 10 && !memcmp(line, "Proc-Type:", 10) && !memcmp(line + n - 9, "ENCRYPTED", 9)
                       ? KEYFILE_PASSWORD : KEYFILE_BAD;
        for (size_t i = 0; i < n; i++) {
            if (line[i] == '=' && have % 4 >= 2 && have % 4 + pads < 4) {
                pads++;
                continue;
            }
            int d = digit(line[i]);
            if (d < 0 || pads)
                return KEYFILE_BAD;
            bits = bits << 6 | (uint32_t)d;
            unsigned in = ++have % 4;   // each character of four but the first completes a byte
            if (in != 1)
                text[(*got)++] = (uint8_t)(bits >> (in ? 8 - 2 * in : 0));
        }
    }
    return KEYFILE_BAD;                 // no END
}

static keyfile_result_t parse(uint8_t *text, size_t len, keyfile_t *out) {
    static const char SEC1[] = "EC PRIVATE KEY", PKCS8[] = "PRIVATE KEY", SPKI[] = "PUBLIC KEY";
    const uint8_t *line, *label;
    size_t at = 0, n, k, got;
    while (line_at(text, len, &at, &line, &n)) {
        if (!marker(line, n, BEGIN, &label, &k))
            continue;
        if (label_is(label, k, "ENCRYPTED PRIVATE KEY"))
            return KEYFILE_PASSWORD;
        const char *want = label_is(label, k, SEC1) ? SEC1 : label_is(label, k, PKCS8) ? PKCS8
                         : label_is(label, k, SPKI) ? SPKI : NULL;
        if (!want)
            continue;                   // EC PARAMETERS, or nothing of ours
        keyfile_result_t r = body(text, len, &at, want, &got);
        if (r != KEYFILE_OK)
            return r;
        der_t d = {text, got};
        return want == SEC1 ? ec_private(d, false, out) : want == PKCS8 ? pkcs8(d, out) : spki(d, out);
    }
    return KEYFILE_NONE;
}

keyfile_result_t keyfile_parse(uint8_t *text, size_t len, keyfile_t *out) {
    memset(out, 0, sizeof(*out));
    keyfile_result_t r = parse(text, len, out);
    if (r != KEYFILE_OK)
        memset(out, 0, sizeof(*out));
    return r;
}

// --- writing -------------------------------------------------------------------------------------

static size_t put(char *to, const char *text) {
    size_t n = strlen(text);
    memcpy(to, text, n);
    return n;
}

// PEM: lines of 64 characters between the markers.
static size_t pem(char *to, const char *label, const uint8_t *der, size_t len) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = put(to, BEGIN);
    n += put(to + n, label);
    n += put(to + n, "-----\n");
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)der[i] << 16 | (i + 1 < len ? (uint32_t)der[i + 1] << 8 : 0) |
                     (i + 2 < len ? der[i + 2] : 0);
        to[n++] = set[v >> 18];
        to[n++] = set[v >> 12 & 63];
        to[n++] = i + 1 < len ? set[v >> 6 & 63] : '=';
        to[n++] = i + 2 < len ? set[v & 63] : '=';
        if (i % 48 == 45 && i + 3 < len)
            to[n++] = '\n';
    }
    n += put(to + n, "\n" END);
    n += put(to + n, label);
    return n + put(to + n, "-----\n");
}

size_t keyfile_write_private(const uint8_t priv[32], const uint8_t pub[64], char out[KEYFILE_PRIVATE_LEN]) {
    static const uint8_t before[] = {0x30, 0x74, 0x02, 0x01, 0x01, 0x04, 0x20};
    static const uint8_t between[] = {0xa0, 0x07, 0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x0a,
                                      0xa1, 0x44, 0x03, 0x42, 0x00, 0x04};
    uint8_t der[sizeof(before) + 32 + sizeof(between) + 64];
    memcpy(der, before, sizeof(before));
    memcpy(der + sizeof(before), priv, 32);
    memcpy(der + sizeof(before) + 32, between, sizeof(between));
    memcpy(der + sizeof(before) + 32 + sizeof(between), pub, 64);
    size_t n = pem(out, "EC PRIVATE KEY", der, sizeof(der));
    volatile uint8_t *wipe = der;
    for (size_t i = 0; i < sizeof(der); i++)
        wipe[i] = 0;
    return n;
}

size_t keyfile_write_public(const uint8_t pub[64], char out[KEYFILE_PUBLIC_LEN]) {
    static const uint8_t before[] = {
        0x30, 0x56, 0x30, 0x10, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
        0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x0a, 0x03, 0x42, 0x00, 0x04};
    uint8_t der[sizeof(before) + 64];
    memcpy(der, before, sizeof(before));
    memcpy(der + sizeof(before), pub, 64);
    return pem(out, "PUBLIC KEY", der, sizeof(der));
}

const char *keyfile_result_text(keyfile_result_t r) {
    switch (r) {
    case KEYFILE_OK:         return "a signing key";
    case KEYFILE_NONE:       return "no key in it (a PEM file is expected)";
    case KEYFILE_PASSWORD:   return "it has a password: take it off with 'openssl ec' on a PC";
    case KEYFILE_CURVE:      return "not a firmware signing key: those are of the curve secp256k1";
    case KEYFILE_COMPRESSED: return "its public half is compressed: on a PC, openssl ec -in <key.pem> "
                                    "-conv_form uncompressed -out <new.pem> (a public key: -pubin -pubout too)";
    case KEYFILE_BAD:        return "a damaged key";
    }
    return "?";
}
