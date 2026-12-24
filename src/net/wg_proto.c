// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_proto.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/blake2.h>
#include <wolfssl/wolfcrypt/chacha20_poly1305.h>
#include <wolfssl/wolfcrypt/curve25519.h>

enum { MSG_INITIATION = 1, MSG_RESPONSE = 2, MSG_COOKIE = 3, MSG_DATA = 4 };

#define HASH_LEN    32
#define MAC_LEN     16
#define TAG_LEN     CHACHA20_POLY1305_AEAD_AUTHTAG_SIZE

// Where the fields are. All messages: type (1), zero (3).
#define INIT_SENDER         4
#define INIT_EPHEMERAL      8
#define INIT_STATIC         40                      // 32 and a tag
#define INIT_STAMP          88                      // 12 and a tag
#define INIT_MAC1           116
#define INIT_MAC2           132
#define RESP_SENDER         4
#define RESP_RECEIVER       8
#define RESP_EPHEMERAL      12
#define RESP_NOTHING        44                      // a tag alone
#define RESP_MAC1           60
#define COOKIE_RECEIVER     4
#define COOKIE_NONCE        8                       // 24
#define COOKIE_COOKIE       32                      // 16 and a tag
#define DATA_RECEIVER       4
#define DATA_COUNTER        8

#define KEEP_MS             (3u * WG_REJECT_AFTER_MS)   // then unused keys are wiped
#define REPLAY_BITS         64u
#define COUNTER_REKEY       (UINT64_C(1) << 60)
#define COUNTER_REJECT      (UINT64_MAX - (UINT64_C(1) << 13))
#define TAI64_EPOCH         (UINT64_C(0x4000000000000000) + 10)
#define STAMP_STEP_NS       0x1000000u              // 16.8 ms: the time sent is no finer than this

static void wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p) {
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> 8 * i);
}

static void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

// Equal? In the same time whatever the answer.
static bool same(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t d = 0;
    for (size_t i = 0; i < len; i++)
        d |= a[i] ^ b[i];
    return d == 0;
}

// --- primitives ---------------------------------------------------------------------------------

// BLAKE2s of a then b; out may be either.
static bool hash2(uint8_t out[HASH_LEN], const void *a, size_t a_len, const void *b,
                  size_t b_len) {
    Blake2s s;
    bool ok = wc_InitBlake2s(&s, HASH_LEN) == 0 && wc_Blake2sUpdate(&s, a, (word32)a_len) == 0 &&
              (!b_len || wc_Blake2sUpdate(&s, b, (word32)b_len) == 0) &&
              wc_Blake2sFinal(&s, out, HASH_LEN) == 0;
    wipe(&s, sizeof(s));
    return ok;
}

// Keyed BLAKE2s, 16 bytes.
static bool mac(uint8_t out[MAC_LEN], const uint8_t *key, size_t key_len, const void *in,
                size_t len) {
    Blake2s s;
    bool ok = wc_InitBlake2s_WithKey(&s, MAC_LEN, key, (word32)key_len) == 0 &&
              wc_Blake2sUpdate(&s, in, (word32)len) == 0 &&
              wc_Blake2sFinal(&s, out, MAC_LEN) == 0;
    wipe(&s, sizeof(s));
    return ok;
}

// WireGuard's KDF1 to KDF3: HKDF with HMAC-BLAKE2s, the chain as salt. out2 and out3 may be
// NULL; any output may be the chain.
static bool kdf(const uint8_t chain[HASH_LEN], const uint8_t *in, size_t in_len, uint8_t *out1,
                uint8_t *out2, uint8_t *out3) {
    uint8_t *const outs[] = {out1, out2, out3};
    uint8_t prk[HASH_LEN], block[HASH_LEN + 1];
    static const uint8_t none[1];
    bool ok = wc_Blake2sHmac(in_len ? in : none, in_len, chain, HASH_LEN, prk, HASH_LEN) == 0;
    size_t before = 0;                      // block: the output before, and this one's number
    for (unsigned i = 0; ok && i < 3 && outs[i]; i++) {
        uint8_t next[HASH_LEN];
        block[before] = (uint8_t)(i + 1);
        ok = wc_Blake2sHmac(block, before + 1, prk, HASH_LEN, next, HASH_LEN) == 0;
        if (ok) {
            memcpy(outs[i], next, HASH_LEN);
            memcpy(block, next, HASH_LEN);
        }
        before = HASH_LEN;
        wipe(next, sizeof(next));
    }
    wipe(prk, sizeof(prk));
    wipe(block, sizeof(block));
    return ok;
}

static void clamp(uint8_t k[WG_KEY_LEN]) {
    k[0] &= 248;
    k[31] = (uint8_t)((k[31] & 127) | 64);
}

// X25519. False for a public key that gives an all-zero secret, too.
static bool dh(uint8_t out[WG_KEY_LEN], const uint8_t priv[WG_KEY_LEN],
               const uint8_t pub[WG_KEY_LEN]) {
    static const uint8_t zero[WG_KEY_LEN];
    curve25519_key a, b;
    word32 len = WG_KEY_LEN;
    if (wc_curve25519_init(&a) != 0)
        return false;
    if (wc_curve25519_init(&b) != 0) {
        wc_curve25519_free(&a);
        return false;
    }
    bool ok =
        wc_curve25519_import_private_ex(priv, WG_KEY_LEN, &a, EC25519_LITTLE_ENDIAN) == 0 &&
        wc_curve25519_import_public_ex(pub, WG_KEY_LEN, &b, EC25519_LITTLE_ENDIAN) == 0 &&
        wc_curve25519_shared_secret_ex(&a, &b, out, &len, EC25519_LITTLE_ENDIAN) == 0 &&
        !same(out, zero, WG_KEY_LEN);
    wc_curve25519_free(&a);
    wc_curve25519_free(&b);
    return ok;
}

static void nonce(uint8_t iv[CHACHA20_POLY1305_AEAD_IV_SIZE], uint64_t counter) {
    memset(iv, 0, 4);
    put64(iv + 4, counter);
}

// Seal len bytes, then the tag. In place if out is in.
static bool seal(uint8_t *out, const uint8_t key[WG_KEY_LEN], uint64_t counter, const uint8_t *in,
                 size_t len, const uint8_t *ad, size_t ad_len) {
    uint8_t iv[CHACHA20_POLY1305_AEAD_IV_SIZE];
    nonce(iv, counter);
    return wc_ChaCha20Poly1305_Encrypt(key, iv, ad, (word32)ad_len, in, (word32)len, out,
                                       out + len) == 0;
}

// Open len bytes and the tag after them. On failure out holds rubbish.
static bool unseal(uint8_t *out, const uint8_t key[WG_KEY_LEN], uint64_t counter,
                   const uint8_t *in, size_t len, const uint8_t *ad, size_t ad_len) {
    uint8_t iv[CHACHA20_POLY1305_AEAD_IV_SIZE];
    nonce(iv, counter);
    return wc_ChaCha20Poly1305_Decrypt(key, iv, ad, (word32)ad_len, in, (word32)len, in + len,
                                       out) == 0;
}

// The key of the MACs and cookies made for whoever has this public key.
static bool label_key(uint8_t out[HASH_LEN], const char label[8], const uint8_t pub[WG_KEY_LEN]) {
    return hash2(out, label, 8, pub, WG_KEY_LEN);
}

// --- keys ---------------------------------------------------------------------------------------

bool wg_public_key(const uint8_t priv[WG_KEY_LEN], uint8_t pub[WG_KEY_LEN]) {
    uint8_t k[WG_KEY_LEN];
    memcpy(k, priv, sizeof(k));
    clamp(k);
    bool ok = wc_curve25519_make_pub(WG_KEY_LEN, pub, WG_KEY_LEN, k) == 0;
    wipe(k, sizeof(k));
    return ok;
}

bool wg_make_key(wg_random_fn random, void *random_ctx, uint8_t priv[WG_KEY_LEN],
                 uint8_t pub[WG_KEY_LEN]) {
    if (random(random_ctx, priv, WG_KEY_LEN)) {
        clamp(priv);
        if (wg_public_key(priv, pub))
            return true;
    }
    wipe(priv, WG_KEY_LEN);
    return false;
}

void wg_wipe(wg_t *w) {
    wipe(w, sizeof(*w));
}

bool wg_init(wg_t *w, const uint8_t priv[WG_KEY_LEN], const uint8_t peer_pub[WG_KEY_LEN],
             const uint8_t *psk, unsigned persistent_s, wg_random_fn random, void *random_ctx,
             uint64_t now_ms) {
    memset(w, 0, sizeof(*w));
    memcpy(w->priv, priv, WG_KEY_LEN);
    clamp(w->priv);
    memcpy(w->peer_pub, peer_pub, WG_KEY_LEN);
    if (psk)
        memcpy(w->psk, psk, WG_KEY_LEN);
    w->persistent_ms = persistent_s * 1000u;
    w->random = random;
    w->random_ctx = random_ctx;
    w->traffic_ms = now_ms;
    if (!wg_public_key(w->priv, w->pub) || !dh(w->static_secret, w->priv, w->peer_pub)) {
        wg_wipe(w);
        return false;
    }
    if (w->persistent_ms)
        wg_want(w, now_ms);                 // up at once, not after the first interval
    return true;
}

// --- sessions and timers ------------------------------------------------------------------------

static bool usable(const wg_session_t *s, uint64_t now_ms) {
    return s->valid && now_ms - s->born_ms < WG_REJECT_AFTER_MS;
}

bool wg_up(const wg_t *w, uint64_t now_ms) {
    return usable(&w->current, now_ms) && w->current.send_counter < COUNTER_REJECT;
}

void wg_want(wg_t *w, uint64_t now_ms) {
    if (!w->wanted) {
        w->wanted = true;
        w->wanted_ms = now_ms;
    }
}

static void drop_handshake(wg_t *w) {
    w->hs = WG_HS_NONE;
    wipe(w->hs_priv, sizeof(w->hs_priv));
    wipe(w->hs_chain, sizeof(w->hs_chain));
    wipe(w->rx_chain, sizeof(w->rx_chain));
}

void wg_expire(wg_t *w, uint64_t now_ms) {
    if (w->current.valid && now_ms - w->current.born_ms >= KEEP_MS)
        wipe(&w->current, sizeof(w->current));
    if (w->previous.valid && now_ms - w->previous.born_ms >= WG_REJECT_AFTER_MS)
        wipe(&w->previous, sizeof(w->previous));
    if (w->hs != WG_HS_NONE && now_ms - w->tried_ms >= KEEP_MS)
        drop_handshake(w);                  // no answer to it can come any more
}

wg_due_t wg_due(wg_t *w, uint64_t now_ms) {
    wg_expire(w, now_ms);
    // Data went out and nothing came back, not even the keepalive that would have said so.
    if (w->unanswered && now_ms - w->unanswered_ms >= WG_KEEPALIVE_MS + WG_REKEY_TIMEOUT_MS) {
        w->unanswered = false;
        wg_want(w, now_ms);
    }
    if (w->persistent_ms && !wg_up(w, now_ms))
        wg_want(w, now_ms);
    if (w->wanted) {
        if (now_ms - w->wanted_ms >= WG_REKEY_ATTEMPT_MS) {
            // Given up, until there's a packet to send again. A kept-up session is tried for
            // without end: the peer may be away for days.
            w->wanted = false;
            drop_handshake(w);
            return WG_DUE_NOTHING;
        }
        // Not over a response that is here and still being worked through, however late it came.
        if (w->hs < WG_HS_RESPONSE_EE && (!w->tried || now_ms - w->tried_ms >= w->retry_ms))
            return WG_DUE_HANDSHAKE;
    }
    if (wg_up(w, now_ms)) {
        if (w->owe_keepalive && now_ms - w->owe_ms >= WG_KEEPALIVE_MS)
            return WG_DUE_KEEPALIVE;
        if (w->persistent_ms && now_ms - w->traffic_ms >= w->persistent_ms)
            return WG_DUE_KEEPALIVE;
    }
    return WG_DUE_NOTHING;
}

// --- the handshake ------------------------------------------------------------------------------

// The time as TAI64N into w->stamp: later than the last one, whatever the clock says.
static void next_stamp(wg_t *w, uint64_t unix_s, uint32_t unix_ns) {
    uint64_t s = unix_s + TAI64_EPOCH, last_s = 0;
    uint32_t ns = unix_ns & ~(STAMP_STEP_NS - 1), last_ns = 0;
    for (int i = 0; i < 8; i++)
        last_s = last_s << 8 | w->stamp[i];
    for (int i = 8; i < 12; i++)
        last_ns = last_ns << 8 | w->stamp[i];
    if (s < last_s || (s == last_s && ns <= last_ns)) {
        s = last_s;
        ns = last_ns + STAMP_STEP_NS;
        if (ns >= 1000000000u) {
            s++;
            ns = 0;
        }
    }
    for (int i = 0; i < 8; i++)
        w->stamp[i] = (uint8_t)(s >> (56 - 8 * i));
    for (int i = 0; i < 4; i++)
        w->stamp[8 + i] = (uint8_t)(ns >> (24 - 8 * i));
}

bool wg_start(wg_t *w, uint64_t now_ms, uint64_t unix_s, uint32_t unix_ns) {
    uint8_t jitter;
    w->hs = WG_HS_NONE;
    w->tried = true;                        // a failure waits its turn like an unanswered try
    w->tried_ms = now_ms;
    w->retry_ms = WG_REKEY_TIMEOUT_MS;
    wg_want(w, now_ms);
    if (!w->random(w->random_ctx, w->hs_priv, sizeof(w->hs_priv)) ||
        !w->random(w->random_ctx, &jitter, sizeof(jitter)))
        return false;
    clamp(w->hs_priv);
    w->retry_ms += jitter * 4u / 3u;        // up to 1/3 s, so that two peers don't keep step
    do {                                    // an index no session here answers to
        uint8_t index[4];
        if (!w->random(w->random_ctx, index, sizeof(index)))
            return false;
        w->hs_local = get32(index);
    } while ((w->current.valid && w->hs_local == w->current.local) ||
             (w->previous.valid && w->hs_local == w->previous.local));
    next_stamp(w, unix_s, unix_ns);
    w->hs = WG_HS_EPHEMERAL;
    return true;
}

static bool make_ephemeral(wg_t *w) {
    static const char name[] = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s";
    static const char ident[] = "WireGuard v1 zx2c4 Jason@zx2c4.com";
    uint8_t *m = w->message;
    memset(m, 0, WG_INITIATION_LEN);
    m[0] = MSG_INITIATION;
    put32(m + INIT_SENDER, w->hs_local);
    return hash2(w->hs_chain, name, sizeof(name) - 1, NULL, 0) &&
           hash2(w->hs_hash, w->hs_chain, HASH_LEN, ident, sizeof(ident) - 1) &&
           hash2(w->hs_hash, w->hs_hash, HASH_LEN, w->peer_pub, WG_KEY_LEN) &&
           wg_public_key(w->hs_priv, m + INIT_EPHEMERAL) &&
           kdf(w->hs_chain, m + INIT_EPHEMERAL, WG_KEY_LEN, w->hs_chain, NULL, NULL) &&
           hash2(w->hs_hash, w->hs_hash, HASH_LEN, m + INIT_EPHEMERAL, WG_KEY_LEN);
}

static bool finish_initiation(wg_t *w, uint64_t now_ms) {
    uint8_t *m = w->message;
    uint8_t secret[WG_KEY_LEN], key[HASH_LEN];
    bool ok = dh(secret, w->hs_priv, w->peer_pub) &&
              kdf(w->hs_chain, secret, sizeof(secret), w->hs_chain, key, NULL) &&
              seal(m + INIT_STATIC, key, 0, w->pub, WG_KEY_LEN, w->hs_hash, HASH_LEN) &&
              hash2(w->hs_hash, w->hs_hash, HASH_LEN, m + INIT_STATIC, WG_KEY_LEN + TAG_LEN) &&
              kdf(w->hs_chain, w->static_secret, WG_KEY_LEN, w->hs_chain, key, NULL) &&
              seal(m + INIT_STAMP, key, 0, w->stamp, sizeof(w->stamp), w->hs_hash, HASH_LEN) &&
              hash2(w->hs_hash, w->hs_hash, HASH_LEN, m + INIT_STAMP,
                    sizeof(w->stamp) + TAG_LEN) &&
              label_key(key, "mac1----", w->peer_pub) &&
              mac(m + INIT_MAC1, key, sizeof(key), m, INIT_MAC1);
    if (ok && w->have_cookie && now_ms - w->cookie_ms < WG_COOKIE_MS)
        ok = mac(m + INIT_MAC2, w->cookie, sizeof(w->cookie), m, INIT_MAC2);
    wipe(secret, sizeof(secret));
    wipe(key, sizeof(key));
    return ok;
}

// A response's first half: the secret of the two ephemeral keys. w->hs_chain and w->hs_hash stay
// as they were after the initiation, so that a forged response doesn't spoil the real one.
static bool response_ee(wg_t *w) {
    const uint8_t *e = w->response + RESP_EPHEMERAL;
    uint8_t secret[WG_KEY_LEN];
    bool ok = kdf(w->hs_chain, e, WG_KEY_LEN, w->rx_chain, NULL, NULL) &&
              dh(secret, w->hs_priv, e) &&
              kdf(w->rx_chain, secret, sizeof(secret), w->rx_chain, NULL, NULL);
    wipe(secret, sizeof(secret));
    return ok;
}

// The second half: our key with its ephemeral, the preshared key, and the proof that the peer
// has them too. Then the session.
static bool response_se(wg_t *w, uint64_t now_ms) {
    const uint8_t *m = w->response, *e = m + RESP_EPHEMERAL;
    uint8_t secret[WG_KEY_LEN], tau[HASH_LEN], key[HASH_LEN], hash[HASH_LEN], nothing[1];
    wg_session_t s = {.valid = true,
                      .local = w->hs_local,
                      .remote = get32(m + RESP_SENDER),
                      .born_ms = now_ms};
    bool ok = dh(secret, w->priv, e) &&
              kdf(w->rx_chain, secret, sizeof(secret), w->rx_chain, NULL, NULL) &&
              kdf(w->rx_chain, w->psk, WG_KEY_LEN, w->rx_chain, tau, key) &&
              hash2(hash, w->hs_hash, HASH_LEN, e, WG_KEY_LEN) &&
              hash2(hash, hash, HASH_LEN, tau, HASH_LEN) &&
              unseal(nothing, key, 0, m + RESP_NOTHING, 0, hash, HASH_LEN) &&
              kdf(w->rx_chain, NULL, 0, s.send_key, s.recv_key, NULL);
    if (ok) {
        w->previous = w->current;
        w->current = s;
    }
    wipe(secret, sizeof(secret));
    wipe(tau, sizeof(tau));
    wipe(key, sizeof(key));
    wipe(hash, sizeof(hash));
    wipe(&s, sizeof(s));
    return ok;
}

wg_step_t wg_step(wg_t *w, uint64_t now_ms) {
    switch (w->hs) {
    case WG_HS_EPHEMERAL:
        if (!make_ephemeral(w))
            break;
        w->hs = WG_HS_STATIC;
        return WG_STEP_MORE;
    case WG_HS_STATIC:
        if (!finish_initiation(w, now_ms))
            break;
        w->hs = WG_HS_SENT;
        w->traffic_ms = now_ms;
        return WG_STEP_SEND;
    case WG_HS_RESPONSE_EE:
        w->hs = response_ee(w) ? WG_HS_RESPONSE_SE : WG_HS_SENT;
        return w->hs == WG_HS_SENT ? WG_STEP_BAD_RESPONSE : WG_STEP_MORE;
    case WG_HS_RESPONSE_SE:
        if (!response_se(w, now_ms)) {
            w->hs = WG_HS_SENT;
            return WG_STEP_BAD_RESPONSE;
        }
        drop_handshake(w);
        w->wanted = false;
        w->tried = false;
        w->unanswered = false;
        w->traffic_ms = now_ms;
        // The peer sends nothing in the new session until it has heard from us in it.
        w->owe_keepalive = true;
        w->owe_ms = now_ms - WG_KEEPALIVE_MS;
        return WG_STEP_UP;
    case WG_HS_NONE:
    case WG_HS_SENT:
        return WG_STEP_NOTHING;
    }
    w->hs = WG_HS_NONE;
    return WG_STEP_FAILED;
}

// --- packets ------------------------------------------------------------------------------------

unsigned wg_indexes(const wg_t *w, uint32_t index[WG_INDEXES]) {
    unsigned n = 0;
    if (w->hs != WG_HS_NONE)
        index[n++] = w->hs_local;
    if (w->current.valid)
        index[n++] = w->current.local;
    if (w->previous.valid)
        index[n++] = w->previous.local;
    return n;
}

bool wg_expected(const uint8_t head[WG_HEAD_LEN], size_t len, const uint32_t *index, unsigned n) {
    size_t receiver;
    if (len < WG_DATA_OVERHEAD || head[1] || head[2] || head[3])
        return false;
    switch (head[0]) {
    case MSG_RESPONSE:
        if (len != WG_RESPONSE_LEN)
            return false;
        receiver = RESP_RECEIVER;
        break;
    case MSG_COOKIE:
        if (len != WG_COOKIE_LEN)
            return false;
        receiver = COOKIE_RECEIVER;
        break;
    case MSG_DATA:
        receiver = DATA_RECEIVER;
        break;
    default:
        return false;                       // an initiation among them (wg_proto.h)
    }
    for (unsigned i = 0; i < n; i++)
        if (index[i] == get32(head + receiver))
            return true;
    return false;
}

static wg_rx_t receive_response(wg_t *w, const uint8_t *msg, size_t len) {
    uint8_t key[HASH_LEN], want[MAC_LEN];
    // The MAC costs little and is checked before any X25519. It proves only that the sender
    // knows our public key.
    if (len != WG_RESPONSE_LEN || w->hs != WG_HS_SENT ||
        get32(msg + RESP_RECEIVER) != w->hs_local || !label_key(key, "mac1----", w->pub) ||
        !mac(want, key, sizeof(key), msg, RESP_MAC1) || !same(want, msg + RESP_MAC1, MAC_LEN))
        return WG_RX_DROP;
    memcpy(w->response, msg, WG_RESPONSE_LEN);
    w->hs = WG_HS_RESPONSE_EE;
    return WG_RX_RESPONSE;
}

static wg_rx_t receive_cookie(wg_t *w, const uint8_t *msg, size_t len, uint64_t now_ms) {
    uint8_t key[HASH_LEN], cookie[sizeof(w->cookie)];
    if (len != WG_COOKIE_LEN || w->hs != WG_HS_SENT ||
        get32(msg + COOKIE_RECEIVER) != w->hs_local || !label_key(key, "cookie--", w->peer_pub) ||
        wc_XChaCha20Poly1305_Decrypt(cookie, sizeof(cookie), msg + COOKIE_COOKIE,
                                     sizeof(cookie) + TAG_LEN, w->message + INIT_MAC1, MAC_LEN,
                                     msg + COOKIE_NONCE, 24, key, sizeof(key)) != 0)
        return WG_RX_DROP;
    memcpy(w->cookie, cookie, sizeof(cookie));
    w->have_cookie = true;
    w->cookie_ms = now_ms;
    return WG_RX_COOKIE;
}

// Was this counter received before, or is it too old to know?
static bool replayed(const wg_session_t *s, uint64_t counter) {
    if (counter >= s->recv_next)
        return false;
    uint64_t back = s->recv_next - 1 - counter;
    return back >= REPLAY_BITS || (s->recv_seen >> back & 1);
}

static void received(wg_session_t *s, uint64_t counter) {
    if (counter >= s->recv_next) {
        uint64_t ahead = counter + 1 - s->recv_next;
        s->recv_seen = ahead >= REPLAY_BITS ? 0 : s->recv_seen << ahead;
        s->recv_next = counter + 1;
    }
    s->recv_seen |= UINT64_C(1) << (s->recv_next - 1 - counter);
}

static wg_rx_t receive_data(wg_t *w, uint8_t *msg, size_t len, uint64_t now_ms, uint8_t **inner,
                            size_t *inner_len) {
    if (len < WG_DATA_OVERHEAD)
        return WG_RX_DROP;
    uint32_t index = get32(msg + DATA_RECEIVER);
    wg_session_t *s = w->current.valid && w->current.local == index     ? &w->current
                      : w->previous.valid && w->previous.local == index ? &w->previous
                                                                        : NULL;
    uint64_t counter = get64(msg + DATA_COUNTER);
    size_t n = len - WG_DATA_OVERHEAD;
    if (!s || !usable(s, now_ms) || counter >= COUNTER_REJECT || replayed(s, counter) ||
        !unseal(msg + WG_DATA_HEADER, s->recv_key, counter, msg + WG_DATA_HEADER, n, NULL, 0))
        return WG_RX_DROP;
    received(s, counter);
    w->unanswered = false;
    w->traffic_ms = now_ms;
    // A session near its end is replaced while the peer is still heard, whether or not there is
    // anything to send.
    if (s == &w->current && now_ms - s->born_ms >=
                                WG_REJECT_AFTER_MS - WG_KEEPALIVE_MS - WG_REKEY_TIMEOUT_MS)
        wg_want(w, now_ms);
    if (!n)
        return WG_RX_KEEPALIVE;
    if (!w->owe_keepalive) {
        w->owe_keepalive = true;
        w->owe_ms = now_ms;
    }
    *inner = msg + WG_DATA_HEADER;
    *inner_len = n;
    return WG_RX_DATA;
}

wg_rx_t wg_receive(wg_t *w, uint8_t *msg, size_t len, uint64_t now_ms, uint8_t **inner,
                   size_t *inner_len) {
    *inner = NULL;
    *inner_len = 0;
    if (len < WG_DATA_OVERHEAD || msg[1] || msg[2] || msg[3])
        return WG_RX_DROP;
    switch (msg[0]) {
    case MSG_RESPONSE:
        return receive_response(w, msg, len);
    case MSG_COOKIE:
        return receive_cookie(w, msg, len, now_ms);
    case MSG_DATA:
        return receive_data(w, msg, len, now_ms, inner, inner_len);
    default:
        return WG_RX_DROP;                  // an initiation among them (wg_proto.h)
    }
}

size_t wg_seal(wg_t *w, uint8_t *buf, size_t cap, size_t len, uint64_t now_ms) {
    wg_session_t *s = &w->current;
    if (!wg_up(w, now_ms)) {
        wg_want(w, now_ms);
        return 0;
    }
    if (cap < WG_DATA_OVERHEAD || len > cap - WG_DATA_OVERHEAD)
        return 0;
    size_t padded = (len + 15) & ~(size_t)15;
    if (padded > cap - WG_DATA_OVERHEAD)
        padded = cap - WG_DATA_OVERHEAD;
    memset(buf + WG_DATA_HEADER + len, 0, padded - len);
    memset(buf, 0, WG_DATA_HEADER);
    buf[0] = MSG_DATA;
    put32(buf + DATA_RECEIVER, s->remote);
    put64(buf + DATA_COUNTER, s->send_counter);
    // The counter is spent even if this fails: no key and nonce are ever used twice.
    if (!seal(buf + WG_DATA_HEADER, s->send_key, s->send_counter++, buf + WG_DATA_HEADER, padded,
              NULL, 0))
        return 0;
    w->owe_keepalive = false;
    w->traffic_ms = now_ms;
    if (len && !w->unanswered) {
        w->unanswered = true;
        w->unanswered_ms = now_ms;
    }
    if (now_ms - s->born_ms >= WG_REKEY_AFTER_MS || s->send_counter >= COUNTER_REKEY)
        wg_want(w, now_ms);
    return WG_DATA_OVERHEAD + padded;
}
