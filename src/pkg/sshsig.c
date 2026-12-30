// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/sshsig.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>

#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/config.h"

#define MAGIC    "SSHSIG"
#define MAGIC_LEN 6
#define KEY_TYPE "ssh-ed25519"
#define HASH     "sha512"
#define NS_MAX   32

#define ARMOR_BEGIN "-----BEGIN SSH SIGNATURE-----\n"
#define B64_MAX 512                     // an Ed25519 signature's base64 is about 240 characters
#define ARMOR_END   "-----END SSH SIGNATURE-----"

// --- SSH's strings: a length of four bytes, then the bytes ----------------------------------------

typedef struct {
    const uint8_t *p;
    size_t n;
} bytes_t;

static bool take(bytes_t *in, bytes_t *s) {
    if (in->n < 4)
        return false;
    uint32_t n = (uint32_t)in->p[0] << 24 | (uint32_t)in->p[1] << 16 | (uint32_t)in->p[2] << 8 | in->p[3];
    if (n > in->n - 4)
        return false;
    *s = (bytes_t){in->p + 4, n};
    in->p += 4 + n;
    in->n -= 4 + n;
    return true;
}

static bool is(bytes_t s, const char *text) {
    return s.n == strlen(text) && memcmp(s.p, text, s.n) == 0;
}

// "ssh-ed25519" and `n` bytes, and nothing after: a public key or a signature.
static bool take_ed25519(bytes_t in, uint8_t *out, size_t n) {
    bytes_t type, data;
    if (!take(&in, &type) || !is(type, KEY_TYPE) || !take(&in, &data) || data.n != n || in.n)
        return false;
    memcpy(out, data.p, n);
    return true;
}

static size_t put(uint8_t *to, const void *data, size_t n) {
    to[0] = to[1] = to[2] = 0;          // n is under 256: a hash, or a name
    to[3] = (uint8_t)n;
    memcpy(to + 4, data, n);
    return 4 + n;
}

// --- a signature --------------------------------------------------------------------------------

const char *sshsig_read(const char *text, size_t len, const char *ns, sshsig_t *s) {
    static const char not_one[] = "not an SSH signature", other_key[] = "not signed with an Ed25519 key";
    memset(s, 0, sizeof(*s));
    const size_t begin = sizeof(ARMOR_BEGIN) - 1, end = sizeof(ARMOR_END) - 1;
    if (len > SSHSIG_TEXT_MAX)
        return "signature too long";
    if (len && text[len - 1] == '\n')
        len--;
    if (len < begin + end || memcmp(text, ARMOR_BEGIN, begin) != 0 ||
        memcmp(text + len - end, ARMOR_END, end) != 0)
        return not_one;
    char b64[B64_MAX];
    size_t n = 0;
    for (size_t i = begin; i < len - end; i++)
        if (text[i] != '\n') {
            if (n == sizeof(b64))
                return other_key;
            b64[n++] = text[i];
        }
    uint8_t blob[B64_MAX * 3 / 4];
    int got = config_base64_decode(b64, n, blob, sizeof(blob));
    if (got < MAGIC_LEN + 4 || memcmp(blob, MAGIC "\0\0\0\1", MAGIC_LEN + 4) != 0)
        return not_one;                                         // or of a later version
    bytes_t in = {blob + MAGIC_LEN + 4, (size_t)got - MAGIC_LEN - 4};
    bytes_t key, space, reserved, hash, sig;
    if (!take(&in, &key) || !take(&in, &space) || !take(&in, &reserved) || !take(&in, &hash) ||
        !take(&in, &sig) || in.n)
        return not_one;
    if (!take_ed25519(key, s->key, sizeof(s->key)) || !take_ed25519(sig, s->sig, sizeof(s->sig)))
        return other_key;
    if (!is(space, ns))
        return "signed for another use";
    if (!is(hash, HASH))
        return "not signed with SHA-512";
    return NULL;
}

#define SIGNED_MAX (MAGIC_LEN + 4 + NS_MAX + 4 + 4 + sizeof(HASH) + 4 + WC_SHA512_DIGEST_SIZE)

// What is signed: the magic, the name of the use, a reserved string, the hash's name, the hash. 0: it failed.
static size_t to_sign(const char *ns, const void *msg, size_t len, uint8_t out[SIGNED_MAX]) {
    uint8_t digest[WC_SHA512_DIGEST_SIZE];
    if (strlen(ns) > NS_MAX || wc_Sha512Hash(msg, (word32)len, digest) != 0)
        return 0;
    size_t n = MAGIC_LEN;
    memcpy(out, MAGIC, MAGIC_LEN);
    n += put(out + n, ns, strlen(ns));
    n += put(out + n, "", 0);
    n += put(out + n, HASH, sizeof(HASH) - 1);
    n += put(out + n, digest, sizeof(digest));
    return n;
}

bool sshsig_good(const sshsig_t *s, const char *ns, const void *msg, size_t len) {
    uint8_t text[SIGNED_MAX];
    size_t n = to_sign(ns, msg, len, text);
    ed25519_key key;
    if (!n || wc_ed25519_init(&key) != 0)
        return false;
    int valid = 0;
    int ret = wc_ed25519_import_public(s->key, sizeof(s->key), &key);
    if (ret == 0)
        ret = wc_ed25519_verify_msg(s->sig, sizeof(s->sig), text, (word32)n, &valid, &key);
    wc_ed25519_free(&key);
    return ret == 0 && valid == 1;
}

// "ssh-ed25519" and `n` bytes, as a string of their own.
static size_t put_ed25519(uint8_t *to, const uint8_t *data, size_t n) {
    uint8_t in[4 + sizeof(KEY_TYPE) - 1 + 4 + 64];
    size_t len = put(in, KEY_TYPE, sizeof(KEY_TYPE) - 1);
    len += put(in + len, data, n);
    return put(to, in, len);
}

size_t sshsig_make(const uint8_t seed[32], const uint8_t pub[32], const char *ns, const void *msg, size_t len,
                   char text[SSHSIG_TEXT_MAX]) {
    uint8_t signs[SIGNED_MAX], sig[64], blob[256];           // 206 bytes with the longest `ns`
    word32 sig_len = sizeof(sig);
    size_t n = to_sign(ns, msg, len, signs);
    ed25519_key key;
    if (!n || wc_ed25519_init(&key) != 0)
        return 0;
    int ret = wc_ed25519_import_private_key(seed, 32, pub, 32, &key);
    if (ret == 0)
        ret = wc_ed25519_sign_msg(signs, (word32)n, sig, &sig_len, &key);
    wc_ed25519_free(&key);
    if (ret != 0)
        return 0;
    memcpy(blob, MAGIC "\0\0\0\1", MAGIC_LEN + 4);
    n = MAGIC_LEN + 4;
    n += put_ed25519(blob + n, pub, 32);
    n += put(blob + n, ns, strlen(ns));
    n += put(blob + n, "", 0);
    n += put(blob + n, HASH, sizeof(HASH) - 1);
    n += put_ed25519(blob + n, sig, sizeof(sig));
    char *b64 = text + SSHSIG_TEXT_MAX - B64_MAX;           // the lines stay before what is still to be read
    word32 b64_len = B64_MAX;
    if (Base64_Encode_NoNl(blob, (word32)n, (byte *)b64, &b64_len) != 0)
        return 0;
    size_t at = sizeof(ARMOR_BEGIN) - 1;
    memcpy(text, ARMOR_BEGIN, at);
    for (size_t i = 0; i < b64_len; i += 70) {          // ssh-keygen's lines
        size_t part = b64_len - i < 70 ? b64_len - i : 70;
        memmove(text + at, b64 + i, part);
        at += part;
        text[at++] = '\n';
    }
    memcpy(text + at, ARMOR_END "\n", sizeof(ARMOR_END "\n"));
    return at + sizeof(ARMOR_END);
}

// --- the trusted keys ---------------------------------------------------------------------------

static void read_key(const char *line, size_t n, sshsig_key_t *k) {
    static const char type[] = KEY_TYPE " ";
    const size_t t = sizeof(type) - 1;
    if (n <= t || memcmp(line, type, t) != 0)
        return;
    const char *b64 = line + t, *space = memchr(b64, ' ', n - t);
    size_t b = space ? (size_t)(space - b64) : n - t;
    uint8_t blob[4 + sizeof(KEY_TYPE) - 1 + 4 + 32];
    int got = config_base64_decode(b64, b, blob, sizeof(blob));
    if (got < 0 || !take_ed25519((bytes_t){blob, (size_t)got}, k->key, sizeof(k->key)))
        return;
    k->ok = true;
    if (!space)
        return;
    size_t left = n - t - b - 1;
    for (; left && space[1] == ' '; space++)            // spaces around a name aren't part of it
        left--;
    while (left && space[left] == ' ')
        left--;
    if (left > SSHSIG_KEY_NAME_MAX)
        left = SSHSIG_KEY_NAME_MAX;
    for (size_t i = 0; i < left; i++)
        k->name[i] = (unsigned char)space[1 + i] < ' ' || space[1 + i] == 0x7f ? '?' : space[1 + i];
}

bool sshsig_next_key(const char *text, size_t len, size_t *at, sshsig_key_t *k) {
    while (*at < len) {
        const char *line = text + *at, *nl = memchr(line, '\n', len - *at);
        size_t n = nl ? (size_t)(nl - line) : len - *at;
        *at += n + (nl != NULL);
        *k = (sshsig_key_t){.line = k->line + 1};
        while (n && line[n - 1] == '\r')
            n--;
        if (!n || line[0] == '#')
            continue;
        read_key(line, n, k);
        return true;
    }
    return false;
}

bool sshsig_trusted(const char *text, size_t len, const uint8_t key[32], sshsig_key_t *k) {
    size_t at = 0;
    *k = (sshsig_key_t){0};
    while (sshsig_next_key(text, len, &at, k))
        if (k->ok && !memcmp(k->key, key, sizeof(k->key)))
            return true;
    return false;
}
