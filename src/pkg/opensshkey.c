// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/opensshkey.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>

#include <wolfssl/wolfcrypt/aes.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "core/config.h"

#define MAGIC    "openssh-key-v1"       // and its NUL
#define KEY_TYPE "ssh-ed25519"
#define CIPHER   "aes256-ctr"
#define KDF      "bcrypt"
#define BLOCK    16
#define BEGIN    "-----BEGIN OPENSSH PRIVATE KEY-----\n"
#define END      "-----END OPENSSH PRIVATE KEY-----\n"
#define LINE     70
#define BLOB_MAX (OPENSSHKEY_TEXT_MAX * 3 / 4)
#define WRITE_MAX 384                   // a file written here, before base64: the longest name gives 354
#define PUBLIC_BLOB (4 + sizeof(KEY_TYPE) - 1 + 4 + 32)

// --- SSH's strings: a length of four bytes, then the bytes ----------------------------------------

typedef struct {
    const uint8_t *p;
    size_t n;
} bytes_t;

static bool take_u32(bytes_t *in, uint32_t *v) {
    if (in->n < 4)
        return false;
    *v = (uint32_t)in->p[0] << 24 | (uint32_t)in->p[1] << 16 | (uint32_t)in->p[2] << 8 | in->p[3];
    in->p += 4;
    in->n -= 4;
    return true;
}

static bool take(bytes_t *in, bytes_t *s) {
    uint32_t n;
    if (!take_u32(in, &n) || n > in->n)
        return false;
    *s = (bytes_t){in->p, n};
    in->p += n;
    in->n -= n;
    return true;
}

static bool is(bytes_t s, const char *text) {
    return s.n == strlen(text) && memcmp(s.p, text, s.n) == 0;
}

static uint8_t *put_u32(uint8_t *to, uint32_t v) {
    for (int i = 3; i >= 0; i--, v >>= 8)
        to[i] = (uint8_t)v;
    return to + 4;
}

static uint8_t *put(uint8_t *to, const void *data, size_t n) {
    to = put_u32(to, (uint32_t)n);
    memcpy(to, data, n);
    return to + n;
}

static uint8_t *put_text(uint8_t *to, const char *text) {
    return put(to, text, strlen(text));
}

static void public_blob(const uint8_t pub[32], uint8_t blob[PUBLIC_BLOB]) {
    put(put_text(blob, KEY_TYPE), pub, 32);
}

// AES-256 in counter mode: the same both ways.
static bool crypt(const uint8_t kdf[OPENSSHKEY_KDF], const uint8_t *in, uint8_t *out, size_t n) {
    Aes aes;
    if (wc_AesInit(&aes, NULL, INVALID_DEVID) != 0)
        return false;
    bool ok = wc_AesSetKeyDirect(&aes, kdf, 32, kdf + 32, AES_ENCRYPTION) == 0 &&
              wc_AesCtrEncrypt(&aes, out, in, (word32)n) == 0;
    wc_AesFree(&aes);
    return ok;
}

// --- reading --------------------------------------------------------------------------------------

// The base64 between the two lines. 0: it isn't such a file.
static size_t unarmor(const char *text, size_t len, char b64[OPENSSHKEY_TEXT_MAX], uint8_t blob[BLOB_MAX]) {
    const size_t begin = sizeof(BEGIN) - 1, end = sizeof(END) - 2;      // without its '\n'
    while (len && (text[len - 1] == '\n' || text[len - 1] == '\r'))
        len--;
    if (len > OPENSSHKEY_TEXT_MAX || len < begin + end || memcmp(text, BEGIN, begin - 1) != 0 ||
        memcmp(text + len - end, END, end) != 0)
        return 0;
    size_t n = 0;
    for (size_t i = begin - 1; i < len - end; i++)
        if (text[i] != '\n' && text[i] != '\r')
            b64[n++] = text[i];
    int got = config_base64_decode(b64, n, blob, BLOB_MAX);
    return got > 0 ? (size_t)got : 0;
}

const char *opensshkey_read(const char *text, size_t len, opensshkey_t *k) {
    static const char not_one[] = "not an OpenSSH private key", other[] = "not an Ed25519 key";
    uint8_t blob[BLOB_MAX];
    memset(k, 0, sizeof(*k));
    if (len > OPENSSHKEY_TEXT_MAX)
        return "too long for an Ed25519 key";
    size_t n = unarmor(text, len, k->b64, blob);
    if (n < sizeof(MAGIC) || memcmp(blob, MAGIC, sizeof(MAGIC)) != 0)
        return not_one;
    bytes_t in = {blob + sizeof(MAGIC), n - sizeof(MAGIC)};
    bytes_t cipher, kdf, options, pub, sealed, type, key, salt;
    uint32_t keys;
    if (!take(&in, &cipher) || !take(&in, &kdf) || !take(&in, &options) || !take_u32(&in, &keys) || keys != 1 ||
        !take(&in, &pub) || !take(&in, &sealed) || in.n)
        return not_one;
    if (!take(&pub, &type) || !is(type, KEY_TYPE) || !take(&pub, &key) || key.n != sizeof(k->pub) || pub.n)
        return other;
    if (is(cipher, "none"))
        return "it has no passphrase (ssh-keygen -p gives it one)";
    if (!is(cipher, CIPHER) || !is(kdf, KDF))
        return "encrypted another way than with " CIPHER;
    if (!take(&options, &salt) || !take_u32(&options, &k->rounds) || options.n || !salt.n ||
        salt.n > sizeof(k->salt) || !k->rounds || !sealed.n || sealed.n % BLOCK)
        return not_one;
    if (k->rounds > OPENSSHKEY_ROUNDS_MAX)
        return "its passphrase takes too many rounds (ssh-keygen -a)";
    if (sealed.n > sizeof(k->sealed))
        return "its name is too long";
    memcpy(k->pub, key.p, sizeof(k->pub));
    memcpy(k->salt, salt.p, salt.n);
    k->salt_len = salt.n;
    memcpy(k->sealed, sealed.p, sealed.n);
    k->sealed_len = sealed.n;
    return NULL;
}

static const char *opened(const opensshkey_t *k, bytes_t in, uint8_t seed[32],
                          char name[OPENSSHKEY_NAME_MAX + 1]) {
    static const char damaged[] = "damaged";
    uint32_t a, b;
    bytes_t type, pub, key, comment;
    if (!take_u32(&in, &a) || !take_u32(&in, &b) || a != b)
        return "wrong passphrase";
    if (!take(&in, &type) || !is(type, KEY_TYPE) || !take(&in, &pub) || pub.n != 32 || !take(&in, &key) ||
        key.n != 64 || !take(&in, &comment) || in.n >= BLOCK)
        return damaged;
    for (size_t i = 0; i < in.n; i++)
        if (in.p[i] != i + 1)
            return damaged;
    if (memcmp(pub.p, k->pub, 32) != 0 || memcmp(key.p + 32, k->pub, 32) != 0)
        return damaged;
    size_t n = comment.n < OPENSSHKEY_NAME_MAX ? comment.n : OPENSSHKEY_NAME_MAX;
    for (size_t i = 0; i < n; i++)
        name[i] = comment.p[i] < ' ' || comment.p[i] == 127 ? '?' : (char)comment.p[i];
    name[n] = '\0';
    memcpy(seed, key.p, 32);
    return NULL;
}

const char *opensshkey_open(const opensshkey_t *k, const uint8_t kdf[OPENSSHKEY_KDF], uint8_t seed[32],
                            char name[OPENSSHKEY_NAME_MAX + 1]) {
    uint8_t plain[sizeof(k->sealed)];
    memset(seed, 0, 32);
    name[0] = '\0';
    const char *why = !crypt(kdf, k->sealed, plain, k->sealed_len) ? "the cipher failed"
                                                                  : opened(k, (bytes_t){plain, k->sealed_len}, seed, name);
    wc_ForceZero(plain, sizeof(plain));
    return why;
}

// --- writing --------------------------------------------------------------------------------------

size_t opensshkey_write(const uint8_t seed[32], const uint8_t pub[32], const char *name,
                        const uint8_t salt[OPENSSHKEY_SALT], uint32_t check, const uint8_t kdf[OPENSSHKEY_KDF],
                        char text[OPENSSHKEY_TEXT_MAX]) {
    if (strlen(name) > OPENSSHKEY_NAME_MAX)
        return 0;
    uint8_t plain[256], blob[WRITE_MAX], public[PUBLIC_BLOB];
    public_blob(pub, public);
    uint8_t *p = put_u32(put_u32(plain, check), check);
    p = put(put_text(p, KEY_TYPE), pub, 32);
    p = put_u32(p, 64);
    memcpy(p, seed, 32);
    memcpy(p + 32, pub, 32);
    p = put_text(p + 64, name);
    for (uint8_t i = 1; (p - plain) % BLOCK; i++)
        *p++ = i;
    size_t n = (size_t)(p - plain);

    memcpy(blob, MAGIC, sizeof(MAGIC));
    uint8_t *b = put_text(put_text(blob + sizeof(MAGIC), CIPHER), KDF);
    b = put_u32(b, 4 + OPENSSHKEY_SALT + 4);
    b = put_u32(put(b, salt, OPENSSHKEY_SALT), OPENSSHKEY_ROUNDS);
    b = put(put_u32(b, 1), public, sizeof(public));
    b = put_u32(b, (uint32_t)n);
    bool ok = crypt(kdf, plain, b, n);
    wc_ForceZero(plain, sizeof(plain));
    // The base64 goes to the end of `text`, and from there into its lines, which stay before what is still to be read.
    enum { B64_ROOM = WRITE_MAX * 4 / 3 + 8, B64_AT = OPENSSHKEY_TEXT_MAX - B64_ROOM };
    _Static_assert(B64_AT > sizeof(BEGIN) + B64_ROOM / LINE + 1, "the lines don't overtake it");
    const char *b64 = text + B64_AT;
    word32 b64_len = B64_ROOM;
    if (!ok || Base64_Encode_NoNl(blob, (word32)(b + n - blob), (byte *)text + B64_AT, &b64_len) != 0)
        return 0;
    size_t at = sizeof(BEGIN) - 1;
    memcpy(text, BEGIN, at);
    for (size_t i = 0; i < b64_len; i += LINE) {
        size_t part = b64_len - i < LINE ? b64_len - i : LINE;
        memmove(text + at, b64 + i, part);
        at += part;
        text[at++] = '\n';
    }
    memcpy(text + at, END, sizeof(END));
    return at + sizeof(END) - 1;
}

size_t opensshkey_public(const uint8_t pub[32], const char *name, char text[OPENSSHKEY_PUBLIC_MAX]) {
    uint8_t blob[PUBLIC_BLOB];
    char b64[PUBLIC_BLOB * 4 / 3 + 8];
    word32 n = sizeof(b64);
    public_blob(pub, blob);
    if (strlen(name) > OPENSSHKEY_NAME_MAX || Base64_Encode_NoNl(blob, sizeof(blob), (byte *)b64, &n) != 0)
        return 0;
    int len = snprintf(text, OPENSSHKEY_PUBLIC_MAX, KEY_TYPE " %.*s%s%s\n", (int)n, b64, name[0] ? " " : "", name);
    return len > 0 && len < OPENSSHKEY_PUBLIC_MAX ? (size_t)len : 0;
}
