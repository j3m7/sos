// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_TLS_PROFILE_H
#define SOS_TLS_PROFILE_H

// TLS handshake profiling (issue #219), built only with -DSOS_TLS_PROFILE=ON. tls_profile.c
// wraps wolfCrypt's slow entry points with the linker's --wrap (the list is in CMakeLists.txt):
// each wrapper adds its call's time to the table tls_prof_current points to, which tls.c sets to
// the handshaking connection's table for the length of one wolfSSL_connect() call, on core 0.
// With it NULL (any other time: SSH key exchange, health self-tests) a wrapper only passes the
// call on. tls.c logs the totals when the handshake ends (docs/development.md, "Profiling the
// TLS handshake").

#include <stdint.h>

typedef enum {
    TLS_PROF_X25519_KEY,    // wc_curve25519_make_key: our X25519 key share
    TLS_PROF_X25519_SHARED, // wc_curve25519_shared_secret_ex
    TLS_PROF_P256_KEY,      // wc_ecc_make_key_ex: our P-256 key share (after a HelloRetryRequest)
    TLS_PROF_P256_SHARED,   // wc_ecc_shared_secret
    TLS_PROF_ECDSA_VERIFY,  // wc_ecc_verify_hash: certificate signatures and CertificateVerify
    TLS_PROF_RSA_VERIFY,    // wc_RsaSSL_VerifyInline: PKCS#1 v1.5, certificate signatures
    TLS_PROF_PSS_TLS,       // wc_RsaPSS_VerifyInline: RSA-PSS CertificateVerify (internal.c)
    TLS_PROF_PSS_CERT,      // wc_RsaPSS_VerifyInline_ex: RSA-PSS certificate signatures (asn.c)
    TLS_PROF_CERT_PARSE,    // ParseCertRelative from internal.c: one certificate's parse and its
                            // signature check; includes the verify rows above made from it
    TLS_PROF_CHAIN_DECODE,  // tls.c's own decoding of the chain for the log (subtract it)
    TLS_PROF_OPS
} tls_prof_op_t;

typedef struct {
    uint32_t n[TLS_PROF_OPS];       // calls
    uint32_t us[TLS_PROF_OPS];      // time in them, microseconds
} tls_prof_ops_t;

extern tls_prof_ops_t *tls_prof_current;
extern const char *const tls_prof_op_names[TLS_PROF_OPS];

#endif
