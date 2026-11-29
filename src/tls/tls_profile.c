// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The --wrap wrappers for TLS handshake profiling (tls_profile.h). Built only with
// -DSOS_TLS_PROFILE=ON, which also gives the linker the matching -Wl,--wrap=<symbol> options.
// --wrap redirects references between object files only: a call inside one file (ecc.c's
// wc_ecc_verify_hash calling its own wc_ecc_verify_hash_ex, asn.c's wc_ParseCert calling
// ParseCertRelative) goes straight to the function and isn't counted.

#include "tls/tls_profile.h"

#include "pico/time.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/curve25519.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/rsa.h>

tls_prof_ops_t *tls_prof_current;

const char *const tls_prof_op_names[TLS_PROF_OPS] = {
    [TLS_PROF_X25519_KEY] = "x25519k",
    [TLS_PROF_X25519_SHARED] = "x25519s",
    [TLS_PROF_P256_KEY] = "p256k",
    [TLS_PROF_P256_SHARED] = "p256s",
    [TLS_PROF_ECDSA_VERIFY] = "ecdsav",
    [TLS_PROF_RSA_VERIFY] = "rsav",
    [TLS_PROF_PSS_TLS] = "pssv",
    [TLS_PROF_PSS_CERT] = "psscv",
    [TLS_PROF_CERT_PARSE] = "certp",
    [TLS_PROF_CHAIN_DECODE] = "dec",
};

int __real_wc_curve25519_make_key(WC_RNG *rng, int keysize, curve25519_key *key);
int __wrap_wc_curve25519_make_key(WC_RNG *rng, int keysize, curve25519_key *key);
int __real_wc_curve25519_shared_secret_ex(curve25519_key *priv, curve25519_key *pub, byte *out,
                                          word32 *outlen, int endian);
int __wrap_wc_curve25519_shared_secret_ex(curve25519_key *priv, curve25519_key *pub, byte *out,
                                          word32 *outlen, int endian);
int __real_wc_ecc_make_key_ex(WC_RNG *rng, int keysize, ecc_key *key, int curve_id);
int __wrap_wc_ecc_make_key_ex(WC_RNG *rng, int keysize, ecc_key *key, int curve_id);
int __real_wc_ecc_shared_secret(ecc_key *priv, ecc_key *pub, byte *out, word32 *outlen);
int __wrap_wc_ecc_shared_secret(ecc_key *priv, ecc_key *pub, byte *out, word32 *outlen);
int __real_wc_ecc_verify_hash(const byte *sig, word32 siglen, const byte *hash, word32 hashlen,
                              int *res, ecc_key *key);
int __wrap_wc_ecc_verify_hash(const byte *sig, word32 siglen, const byte *hash, word32 hashlen,
                              int *res, ecc_key *key);
int __real_wc_RsaSSL_VerifyInline(byte *in, word32 inLen, byte **out, RsaKey *key);
int __wrap_wc_RsaSSL_VerifyInline(byte *in, word32 inLen, byte **out, RsaKey *key);
int __real_wc_RsaPSS_VerifyInline(byte *in, word32 inLen, byte **out, enum wc_HashType hash,
                                  int mgf, RsaKey *key);
int __wrap_wc_RsaPSS_VerifyInline(byte *in, word32 inLen, byte **out, enum wc_HashType hash,
                                  int mgf, RsaKey *key);
int __real_wc_RsaPSS_VerifyInline_ex(byte *in, word32 inLen, byte **out, enum wc_HashType hash,
                                     int mgf, int saltLen, RsaKey *key);
int __wrap_wc_RsaPSS_VerifyInline_ex(byte *in, word32 inLen, byte **out, enum wc_HashType hash,
                                     int mgf, int saltLen, RsaKey *key);
int __real_ParseCertRelative(DecodedCert *cert, int type, int verify, void *cm, Signer *extraCa);
int __wrap_ParseCertRelative(DecodedCert *cert, int type, int verify, void *cm, Signer *extraCa);

// Run `call` (an int expression), adding its time to the current table under `op`.
#define PROF_CALL(op, call)                                                                      \
    do {                                                                                         \
        tls_prof_ops_t *table = tls_prof_current;                                                \
        if (!table)                                                                              \
            return call;                                                                         \
        uint64_t t0 = time_us_64();                                                              \
        int ret = call;                                                                          \
        table->n[op]++;                                                                          \
        table->us[op] += (uint32_t)(time_us_64() - t0);                                          \
        return ret;                                                                              \
    } while (0)

int __wrap_wc_curve25519_make_key(WC_RNG *rng, int keysize, curve25519_key *key) {
    PROF_CALL(TLS_PROF_X25519_KEY, __real_wc_curve25519_make_key(rng, keysize, key));
}

int __wrap_wc_curve25519_shared_secret_ex(curve25519_key *priv, curve25519_key *pub, byte *out,
                                          word32 *outlen, int endian) {
    PROF_CALL(TLS_PROF_X25519_SHARED,
              __real_wc_curve25519_shared_secret_ex(priv, pub, out, outlen, endian));
}

int __wrap_wc_ecc_make_key_ex(WC_RNG *rng, int keysize, ecc_key *key, int curve_id) {
    PROF_CALL(TLS_PROF_P256_KEY, __real_wc_ecc_make_key_ex(rng, keysize, key, curve_id));
}

int __wrap_wc_ecc_shared_secret(ecc_key *priv, ecc_key *pub, byte *out, word32 *outlen) {
    PROF_CALL(TLS_PROF_P256_SHARED, __real_wc_ecc_shared_secret(priv, pub, out, outlen));
}

int __wrap_wc_ecc_verify_hash(const byte *sig, word32 siglen, const byte *hash, word32 hashlen,
                              int *res, ecc_key *key) {
    PROF_CALL(TLS_PROF_ECDSA_VERIFY,
              __real_wc_ecc_verify_hash(sig, siglen, hash, hashlen, res, key));
}

int __wrap_wc_RsaSSL_VerifyInline(byte *in, word32 inLen, byte **out, RsaKey *key) {
    PROF_CALL(TLS_PROF_RSA_VERIFY, __real_wc_RsaSSL_VerifyInline(in, inLen, out, key));
}

int __wrap_wc_RsaPSS_VerifyInline(byte *in, word32 inLen, byte **out, enum wc_HashType hash,
                                  int mgf, RsaKey *key) {
    PROF_CALL(TLS_PROF_PSS_TLS, __real_wc_RsaPSS_VerifyInline(in, inLen, out, hash, mgf, key));
}

int __wrap_wc_RsaPSS_VerifyInline_ex(byte *in, word32 inLen, byte **out, enum wc_HashType hash,
                                     int mgf, int saltLen, RsaKey *key) {
    PROF_CALL(TLS_PROF_PSS_CERT,
              __real_wc_RsaPSS_VerifyInline_ex(in, inLen, out, hash, mgf, saltLen, key));
}

int __wrap_ParseCertRelative(DecodedCert *cert, int type, int verify, void *cm, Signer *extraCa) {
    PROF_CALL(TLS_PROF_CERT_PARSE, __real_ParseCertRelative(cert, type, verify, cm, extraCa));
}
