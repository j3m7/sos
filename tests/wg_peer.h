// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The other end of src/net/wg_proto.c for its tests and fuzzer: a WireGuard responder, written
// from the paper and sharing no code with wg_proto.c but wolfCrypt. (tests/test_wg_proto.c also
// has a recorded exchange with Linux, and tools/test/wg-interop.py runs against it.)

#ifndef SOS_WG_PEER_H
#define SOS_WG_PEER_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/blake2.h>
#include <wolfssl/wolfcrypt/chacha20_poly1305.h>
#include <wolfssl/wolfcrypt/curve25519.h>

typedef struct {
    uint8_t priv[32], pub[32], psk[32];
    uint8_t other[32];                      // the public key an initiation carried
    uint8_t stamp[12];                      // and its timestamp
    uint8_t ck[32], h[32], their_e[32];
    uint32_t local, remote;
    uint8_t send[32], recv[32];
    uint64_t counter;
} wg_peer_t;

static inline void wgp_ok(int r) {
    if (r)
        abort();
}

static inline void wgp_hash(uint8_t *h, const void *in, size_t n) {     // h = HASH(h || in)
    Blake2s s;
    wgp_ok(wc_InitBlake2s(&s, 32));
    wgp_ok(wc_Blake2sUpdate(&s, h, 32));
    wgp_ok(wc_Blake2sUpdate(&s, in, (word32)n));
    wgp_ok(wc_Blake2sFinal(&s, h, 32));
}

static inline void wgp_label(uint8_t out[32], const char *label, const uint8_t pub[32]) {
    uint8_t b[40];
    Blake2s s;
    memcpy(b, label, 8);
    memcpy(b + 8, pub, 32);
    wgp_ok(wc_InitBlake2s(&s, 32));
    wgp_ok(wc_Blake2sUpdate(&s, b, sizeof(b)));
    wgp_ok(wc_Blake2sFinal(&s, out, 32));
}

static inline void wgp_mac(uint8_t out[16], const uint8_t *key, size_t kn, const uint8_t *in,
                           size_t n) {
    Blake2s s;
    wgp_ok(wc_InitBlake2s_WithKey(&s, 16, key, (word32)kn));
    wgp_ok(wc_Blake2sUpdate(&s, in, (word32)n));
    wgp_ok(wc_Blake2sFinal(&s, out, 16));
}

// The chain mixed with `in`: n outputs of 32 bytes, the first the new chain.
static inline void wgp_mix(uint8_t ck[32], const uint8_t *in, size_t in_len, uint8_t *second,
                           uint8_t *third) {
    uint8_t t0[32], t1[33], t2[33], t3[32];
    uint8_t one = 1, empty = 0;
    wgp_ok(wc_Blake2sHmac(in_len ? in : &empty, in_len, ck, 32, t0, 32));
    wgp_ok(wc_Blake2sHmac(&one, 1, t0, 32, t1, 32));
    t1[32] = 2;
    wgp_ok(wc_Blake2sHmac(t1, 33, t0, 32, t2, 32));
    t2[32] = 3;
    wgp_ok(wc_Blake2sHmac(t2, 33, t0, 32, t3, 32));
    memcpy(ck, t1, 32);
    if (second)
        memcpy(second, t2, 32);
    if (third)
        memcpy(third, t3, 32);
}

static inline void wgp_dh(uint8_t out[32], const uint8_t priv[32], const uint8_t pub[32]) {
    curve25519_key a, b;
    word32 n = 32;
    wgp_ok(wc_curve25519_init(&a));
    wgp_ok(wc_curve25519_init(&b));
    wgp_ok(wc_curve25519_import_private_ex(priv, 32, &a, EC25519_LITTLE_ENDIAN));
    wgp_ok(wc_curve25519_import_public_ex(pub, 32, &b, EC25519_LITTLE_ENDIAN));
    wgp_ok(wc_curve25519_shared_secret_ex(&a, &b, out, &n, EC25519_LITTLE_ENDIAN));
}

static inline void wgp_iv(uint8_t iv[12], uint64_t counter) {
    memset(iv, 0, 12);
    for (int i = 0; i < 8; i++)
        iv[4 + i] = (uint8_t)(counter >> 8 * i);
}

static inline bool wgp_open(uint8_t *out, const uint8_t key[32], uint64_t counter,
                            const uint8_t *in, size_t n, const uint8_t *ad, size_t ad_n) {
    uint8_t iv[12];
    wgp_iv(iv, counter);
    return wc_ChaCha20Poly1305_Decrypt(key, iv, ad, (word32)ad_n, in, (word32)n, in + n, out) == 0;
}

static inline void wgp_seal(uint8_t *out, const uint8_t key[32], uint64_t counter,
                            const uint8_t *in, size_t n, const uint8_t *ad, size_t ad_n) {
    uint8_t iv[12];
    wgp_iv(iv, counter);
    wgp_ok(wc_ChaCha20Poly1305_Encrypt(key, iv, ad, (word32)ad_n, in, (word32)n, out, out + n));
}

static inline void wgp_init(wg_peer_t *p, uint8_t fill, const uint8_t *psk) {
    memset(p, 0, sizeof(*p));
    memset(p->priv, fill, 32);
    p->priv[0] &= 248;
    p->priv[31] = (uint8_t)((p->priv[31] & 127) | 64);
    wgp_ok(wc_curve25519_make_pub(32, p->pub, 32, p->priv));
    if (psk)
        memcpy(p->psk, psk, 32);
}

// Take an initiation: false unless every check passes.
static inline bool wgp_initiation(wg_peer_t *p, const uint8_t m[148]) {
    static const char name[] = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s";
    static const char ident[] = "WireGuard v1 zx2c4 Jason@zx2c4.com";
    uint8_t s[32], k[32], tag[16];
    Blake2s b;
    if (m[0] != 1 || m[1] || m[2] || m[3])
        return false;
    wgp_label(k, "mac1----", p->pub);
    wgp_mac(tag, k, 32, m, 116);
    if (memcmp(tag, m + 116, 16))
        return false;
    memcpy(&p->remote, m + 4, 4);
    wgp_ok(wc_InitBlake2s(&b, 32));
    wgp_ok(wc_Blake2sUpdate(&b, (const byte *)name, sizeof(name) - 1));
    wgp_ok(wc_Blake2sFinal(&b, p->ck, 32));
    memcpy(p->h, p->ck, 32);
    wgp_hash(p->h, ident, sizeof(ident) - 1);
    wgp_hash(p->h, p->pub, 32);
    memcpy(p->their_e, m + 8, 32);
    wgp_mix(p->ck, m + 8, 32, NULL, NULL);
    wgp_hash(p->h, m + 8, 32);
    wgp_dh(s, p->priv, p->their_e);
    wgp_mix(p->ck, s, 32, k, NULL);
    if (!wgp_open(p->other, k, 0, m + 40, 32, p->h, 32))
        return false;
    wgp_hash(p->h, m + 40, 48);
    wgp_dh(s, p->priv, p->other);
    wgp_mix(p->ck, s, 32, k, NULL);
    if (!wgp_open(p->stamp, k, 0, m + 88, 12, p->h, 32))
        return false;
    wgp_hash(p->h, m + 88, 28);
    return true;
}

// Answer it: the session's keys, and the response.
static inline void wgp_response(wg_peer_t *p, uint8_t m[92], uint32_t local, uint8_t fill) {
    uint8_t e[32], s[32], tau[32], k[32], none = 0;
    memset(e, fill, 32);
    e[0] &= 248;
    e[31] = (uint8_t)((e[31] & 127) | 64);
    memset(m, 0, 92);
    m[0] = 2;
    p->local = local;
    memcpy(m + 4, &p->local, 4);
    memcpy(m + 8, &p->remote, 4);
    wgp_ok(wc_curve25519_make_pub(32, m + 12, 32, e));
    wgp_mix(p->ck, m + 12, 32, NULL, NULL);
    wgp_hash(p->h, m + 12, 32);
    wgp_dh(s, e, p->their_e);
    wgp_mix(p->ck, s, 32, NULL, NULL);
    wgp_dh(s, e, p->other);
    wgp_mix(p->ck, s, 32, NULL, NULL);
    wgp_mix(p->ck, p->psk, 32, tau, k);
    wgp_hash(p->h, tau, 32);
    wgp_seal(m + 44, k, 0, &none, 0, p->h, 32);
    wgp_label(k, "mac1----", p->other);
    wgp_mac(m + 60, k, 32, m, 60);
    memcpy(p->recv, p->ck, 32);
    wgp_mix(p->recv, NULL, 0, p->send, NULL);
    p->counter = 0;
}

// A data message with this counter: header, len bytes, tag. Returns its length.
static inline size_t wgp_data(wg_peer_t *p, uint8_t *m, uint64_t counter, const void *in,
                              size_t len) {
    uint8_t iv[12];
    wgp_iv(iv, counter);
    memset(m, 0, 16);
    m[0] = 4;
    memcpy(m + 4, &p->remote, 4);
    memcpy(m + 8, iv + 4, 8);
    wgp_seal(m + 16, p->send, counter, in, len, (const uint8_t *)"", 0);
    return len + 32;
}

// A cookie reply to a message with this mac1.
static inline void wgp_cookie(wg_peer_t *p, uint8_t m[64], const uint8_t mac1[16],
                              const uint8_t cookie[16]) {
    uint8_t k[32];
    wgp_label(k, "cookie--", p->pub);
    memset(m, 0, 64);
    m[0] = 3;
    memcpy(m + 4, &p->remote, 4);
    memset(m + 8, 0x5c, 24);
    wgp_ok(wc_XChaCha20Poly1305_Encrypt(m + 32, 32, cookie, 16, mac1, 16, m + 8, 24, k, 32));
}

#endif
