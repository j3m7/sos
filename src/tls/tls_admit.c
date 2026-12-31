// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Admission of new TLS connections (see tls_admit.h). Depends only on the C library, so it builds
// on the host for unit tests.

#include "tls/tls_admit.h"

#define STR_(x) #x
#define STR(x) STR_(x)

bool tls_counts_as_opening(bool plain, bool handshaking, uint64_t now_us, uint64_t deadline_us) {
    return !plain && handshaking && now_us <= deadline_us;
}

const char *tls_admit(unsigned open, unsigned open_user, unsigned open_root, unsigned opening, tls_use_t use,
                      bool plain, size_t heap_free, size_t heap_largest, size_t ring) {
    if (open >= TLS_MAX_CONNS)
        return plain ? "too many connections open" : "too many TLS connections open";
    if (use == TLS_USER && open_user >= TLS_MAX_USER_CONNS)
        return "too many HTTP requests at once (" STR(TLS_MAX_USER_CONNS)
               " at most; try again when one finishes)";
    if (use != TLS_SYSTEM && open_user + open_root >= TLS_MAX_PEOPLE_CONNS)
        return "too many HTTP requests at once (" STR(TLS_MAX_PEOPLE_CONNS)
               " at most, root's included; try again when one finishes)";
    size_t need = plain ? TLS_PLAIN_HEAP_NEEDED : TLS_HEAP_NEEDED;
    if (heap_free < need || (heap_free - need) / TLS_HEAP_NEEDED < (size_t)opening)
        return plain ? "not enough free memory for a connection"
                     : "not enough free memory for a TLS connection";
    size_t block = plain ? ring : ring + TLS_BLOCK_NEEDED;     // both in the one largest piece
    if (heap_largest < block)
        return plain ? TLS_NO_BLOCK_PLAIN : TLS_NO_BLOCK;
    return 0;
}

const char *tls_admit_setup(unsigned opening, bool plain, size_t setup, size_t heap_free,
                            size_t heap_largest) {
    if (plain || !setup)
        return 0;
    size_t others = (size_t)opening * TLS_HEAP_NEEDED;
    if (heap_free < others || heap_free - others < setup + TLS_SETUP_BASE + TLS_ROOTS_HELD(setup))
        return "not enough free memory for a TLS connection (with the card's approved roots)";
    // The context is allocated before the file (tls.c setup_session()) and may come out of the same largest block: it must hold both, as tls_admit() counts its
    // own pair in the one largest piece (#916).
    if (heap_largest < setup + TLS_SETUP_MARGIN)
        return TLS_NO_BLOCK;
    return 0;
}

const char *tls_admit_clock(tls_use_t use, bool plain, bool clock_set) {
    if (use != TLS_SYSTEM && !plain && !clock_set)
        return TLS_CLOCK_NOT_SET;
    return 0;
}

bool tls_host_is_ip(const char *host) {
    if (!host || !*host)
        return false;
    bool digits_dots = true;
    for (const char *p = host; *p; p++) {
        if (*p == ':')
            return true;
        if (!((*p >= '0' && *p <= '9') || *p == '.'))
            digits_dots = false;
    }
    return digits_dots;
}

bool tls_dates_waived(tls_use_t use, bool clock_set, bool relax) {
    return use == TLS_SYSTEM && (!clock_set || relax);
}
