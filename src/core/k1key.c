// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/k1key.h"

#include <stdbool.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssl/wolfcrypt/random.h>

#include "core/heaptag.h"

// Either would put the curve in TLS's hello, and let a certificate bring curve parameters of its own.
#if defined(WOLFSSL_CUSTOM_CURVES) || defined(HAVE_ECC_KOBLITZ)
#error "secp256k1 comes from SOS's patch alone (docs/design/signing.md §4)"
#endif
#ifndef SOS_ECC_SECP256K1
#error "k1key.c needs SOS_ECC_SECP256K1 (config/user_settings.h)"
#endif

typedef struct {
    WC_RNG rng;
    ecc_key key;
    mp_int r, s;
    bool rng_ready, key_ready;
} work_t;

static void work_end(work_t *w) {
    if (!w)
        return;
    if (w->key_ready)
        wc_ecc_free(&w->key);
    if (w->rng_ready)
        wc_FreeRng(&w->rng);
    wc_ForceZero(w, sizeof(*w));
    heap_release(HEAP_FILES, w);
}

static work_t *work_start(void) {
    work_t *w = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*w));
    if (!w)
        return NULL;
    w->rng_ready = wc_InitRng(&w->rng) == 0;
    w->key_ready = w->rng_ready && wc_ecc_init(&w->key) == 0;
    if (w->key_ready)
        return w;
    work_end(w);
    return NULL;
}

static k1key_result_t result(int err) {
    return err == 0 ? K1KEY_OK : err == WC_NO_ERR_TRACE(ECC_PRIV_KEY_E) ? K1KEY_BAD : K1KEY_FAILED;
}

static int load(work_t *w, const uint8_t *priv) {
    return wc_ecc_import_private_key_ex(priv, K1KEY_PRIVATE, NULL, 0, &w->key, ECC_SECP256K1);
}

static int put_public(work_t *w, uint8_t *pub) {
    word32 x = K1KEY_PUBLIC / 2, y = K1KEY_PUBLIC / 2;
    return wc_ecc_export_public_raw(&w->key, pub, &x, pub + K1KEY_PUBLIC / 2, &y);
}

k1key_result_t k1key_make(uint8_t priv[K1KEY_PRIVATE], uint8_t pub[K1KEY_PUBLIC]) {
    work_t *w = work_start();
    word32 len = K1KEY_PRIVATE;
    int err = w ? wc_ecc_make_key_ex(&w->rng, K1KEY_PRIVATE, &w->key, ECC_SECP256K1) : MEMORY_E;
    if (err == 0)
        err = wc_ecc_export_private_only(&w->key, priv, &len);
    if (err == 0)
        err = put_public(w, pub);
    work_end(w);
    if (err) {
        wc_ForceZero(priv, K1KEY_PRIVATE);
        memset(pub, 0, K1KEY_PUBLIC);
    }
    return err ? K1KEY_FAILED : K1KEY_OK;
}

k1key_result_t k1key_public(const uint8_t priv[K1KEY_PRIVATE], uint8_t pub[K1KEY_PUBLIC]) {
    work_t *w = work_start();
    int err = w ? load(w, priv) : MEMORY_E;
    if (err == 0)
        err = wc_ecc_make_pub_ex(&w->key, NULL, &w->rng);
    if (err == 0)
        err = put_public(w, pub);
    work_end(w);
    if (err)
        memset(pub, 0, K1KEY_PUBLIC);
    return result(err);
}

k1key_result_t k1key_sign(const uint8_t priv[K1KEY_PRIVATE], const uint8_t hash[32], uint8_t sig[64]) {
    work_t *w = work_start();
    int err = w ? load(w, priv) : MEMORY_E;
    if (err == 0)
        err = mp_init_multi(&w->r, &w->s, NULL, NULL, NULL, NULL);
    if (err == 0)
        err = wc_ecc_sign_hash_ex(hash, 32, &w->rng, &w->key, &w->r, &w->s);
    if (err == 0)
        err = mp_to_unsigned_bin_len(&w->r, sig, 32);
    if (err == 0)
        err = mp_to_unsigned_bin_len(&w->s, sig + 32, 32);
    work_end(w);
    if (err)
        memset(sig, 0, 64);
    return result(err);
}
