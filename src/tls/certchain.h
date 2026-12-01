// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Building a new /certs/roots.pem with one more root (`tls roots add`, docs/design/
// tls-roots-add.md §4.5): DER to PEM, and the old file plus the new root, within certstore's
// limits. Pure C (no wolfSSL), host-tested; certificates are checked by certcheck.h.

#ifndef SOS_CERTCHAIN_H
#define SOS_CERTCHAIN_H

#include <stddef.h>
#include <stdint.h>

#define CERTCHAIN_FILE_MAX (64 * 1024)  // as CERTSTORE_FILE_MAX
#define CERTCHAIN_COMMENT_MAX 160       // the comment line before the new root, without "# "

// Write `der` as a PEM certificate block ("-----BEGIN CERTIFICATE-----", base64 in lines of
// 64, "-----END CERTIFICATE-----", each line ending in "\n") to `out`. Returns its length, or 0
// if it doesn't fit in `cap` or `len` is 0.
size_t certchain_pem(const uint8_t *der, size_t len, char *out, size_t cap);

// The bytes certchain_pem() writes for `len` bytes of DER.
size_t certchain_pem_len(size_t len);

// Make the comment line's text from `text` (a certificate's name and a host, both chosen by
// others): only printable ASCII is kept (anything else becomes '?'), "--" becomes "- " so no PEM
// marker can form, and the result is cut to CERTCHAIN_COMMENT_MAX. `out` holds
// CERTCHAIN_COMMENT_MAX + 1 bytes.
void certchain_comment(const char *text, char *out);

// The new file: `old` (old_len bytes; may be 0 for no file) followed by "# <comment>\n" and
// `der` as PEM. A PEM `old` is kept byte for byte (a newline is added if it doesn't end in one);
// a DER `old` (no PEM block) is rewritten as PEM, its certificates in order, so the file stays one
// format. The comment is passed through certchain_comment() here. Refused (0, *why set) if `old`
// doesn't parse, already holds `der`, or the result would pass CERTCHAIN_FILE_MAX bytes or
// CERTBUNDLE_MAX_CERTS certificates. The result is parsed again before it's returned: it must
// hold exactly the old certificates and then `der`. Returns its length; `out` holds `cap` bytes
// (CERTCHAIN_FILE_MAX is always enough).
// The bytes certchain_append() needs for old (old_len bytes) plus a der_len-byte certificate:
// a PEM file is copied as it is, a DER one written again as PEM, certificate by certificate.
// CERTCHAIN_FILE_MAX at most (also when old doesn't parse: certchain_append() says why).
size_t certchain_append_cap(const uint8_t *old, size_t old_len, size_t der_len);

size_t certchain_append(const uint8_t *old, size_t old_len, const uint8_t *der, size_t der_len,
                        const char *comment, uint8_t *out, size_t cap, const char **why);

#endif
