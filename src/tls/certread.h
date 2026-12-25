// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Reading a certificate's fields, with no verdict on its signature. Include wolfSSL's settings.h
// first.

#ifndef SOS_CERTREAD_H
#define SOS_CERTREAD_H

#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

// Decode the certificate `dc` was set up with (wc_InitDecodedCert()): 0, or a wolfSSL error.
// As wc_ParseCert(dc, CERT_TYPE, NO_VERIFY, NULL), its checks of the extensions included, but for
// three things:
// - Since 5.9.6 that verifies the signature of every self-issued certificate with the certificate's
//   own key, whatever NO_VERIFY says (up to 1.4 s for a P-521 key, for each root of each connection).
// - It computes a subject key id where there is none, which SOS doesn't read.
// - It copies subjectCN and an RSA publicKey. Here both point into the caller's DER, which must
//   outlive `dc`, and subjectCN has no NUL at its end: use subjectCNLen.
static inline int certread(DecodedCert *dc) {
    int critical = 0;
    int r = DecodeCert(dc, NO_VERIFY, &critical);
    if (r != 0)
        return r;
    if (!dc->isCA && dc->extKeyUsageSet && (dc->extKeyUsage & KEYUSE_KEY_CERT_SIGN))
        return KEYUSAGE_E;                      // RFC 5280 4.2.1.9
    return critical;
}

#endif
