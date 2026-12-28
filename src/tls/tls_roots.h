// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Built-in TLS trust anchors (root CA certificates, DER), compiled into flash only in a build
// without a card (SOS_CARRIER=none), which has nowhere to keep a roots file (#1185). A build with
// a card has none: it trusts the approved roots file alone (certstore.h). Kept small: only the
// roots for servers SOS talks to.

#ifndef SOS_TLS_ROOTS_H
#define SOS_TLS_ROOTS_H

#ifndef TLS_BUILTIN_ROOTS              // a host test sets it to 1
#define TLS_BUILTIN_ROOTS (!SOS_HAVE_FILES)
#endif

#if TLS_BUILTIN_ROOTS
typedef struct {
    const char *name;
    const unsigned char *der;
    unsigned len;
} tls_root_t;

extern const tls_root_t tls_roots[];
extern const unsigned tls_root_count;
#endif

#endif
