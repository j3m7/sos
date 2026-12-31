// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_TLS_ADMIT_H
#define SOS_TLS_ADMIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Whether another TLS connection may open (tls_open()), or a plain TCP one (tls_open_plain(),
// plain http for fetch), which shares the same slots. Pure C, host tested.
//
// Two limits. What ordinary users start (`http`, `sos.http`, `fetch`, a program, `ssh`) may hold
// TLS_MAX_USER_CONNS connections, all of them together; root may take one more (TLS_MAX_PEOPLE_CONNS), so
// that nobody keeps root from the network by holding theirs (docs/design/permissions.md §11). One of the
// TLS_MAX_CONNS is always left for the system (NTS key exchange): however many sessions run `http` at
// once, time sync never fails for want of a connection. And a
// connection needs TLS_HEAP_NEEDED bytes of free heap to start, roughly what one takes at the
// peak of its handshake: rather than let wolfSSL run out halfway (and SSH sessions, Lua or the
// editor fail to allocate meanwhile), it's refused with a clear reason. A plain connection has
// no handshake: it needs only TLS_PLAIN_HEAP_NEEDED.

#define TLS_MAX_CONNS        4
#define TLS_MAX_PEOPLE_CONNS 3      // ordinary users' and root's
#define TLS_MAX_USER_CONNS   2      // ordinary users'
// Measured on the board: a handshake's wolfSSL heap peaks at 22-24 KB (NTS to Cloudflare, HTTPS
// to httpbin), plus the 11.7 KB receive buffer and the caller's buffers: about 40 KB. The rest is
// headroom for everything else allocating meanwhile.
#define TLS_HEAP_NEEDED     (64 * 1024)
// A plain connection: its 11.7 KB receive buffer and the caller's (an http request ~7 KB, fetch's
// 4 KB write buffer), with some headroom.
#define TLS_PLAIN_HEAP_NEEDED (32 * 1024)
// The largest single block wolfSSL takes on a connection (#687), which must fit in one free block
// (heap_largest_free()), not just in the free total: free memory can lie in holes too small for
// it. Measured on dev-1: 4.1-5.0 KB during handshakes (http, fetch, NTS, IMAP, SMTP), and the
// input buffer for a whole record once data comes, 14.3 KB for a near-full 16 KB record; a full
// one (16 KB plus the record's header and MAC/padding) is about 16.6 KB. With some margin:
#define TLS_BLOCK_NEEDED      (18 * 1024)

typedef enum {
    TLS_SYSTEM,         // the firmware's own (NTS)
    TLS_USER,           // started by an ordinary user (http, sos.http, a program)
    TLS_ROOT,           // by root: TLS_USER in all but the number there may be
} tls_use_t;

// NULL if a connection for `use` may open, with `open` connections open (TLS and plain), of which
// `open_user` are TLS_USER and `open_root` TLS_ROOT, and `opening` are TLS connections that haven't finished their
// handshake, `heap_free` bytes of heap free and `heap_largest` in its largest block; otherwise
// why not. Connections still opening haven't reached their peak, so the free heap must cover
// TLS_HEAP_NEEDED for each of them as well as what the new one needs (TLS_HEAP_NEEDED, or
// TLS_PLAIN_HEAP_NEEDED if `plain`): two requests started in the same second don't both count on
// the same free memory. And the new connection's large blocks must fit in the largest free one
// (#687): its `ring` bytes of receive buffer (its TCP window) and, for TLS, wolfSSL's
// TLS_BLOCK_NEEDED as well. They are two allocations; asking for both in the one largest piece
// is conservative (they fit even if nothing else does), so the connection is refused up front
// rather than failing halfway.
#define TLS_NO_BLOCK "not enough free memory in one piece for a TLS connection (free memory " \
                     "is in pieces: 'mem' shows the largest)"
#define TLS_NO_BLOCK_PLAIN "not enough free memory in one piece for a connection (free " \
                           "memory is in pieces: 'mem' shows the largest)"
// Whether a connection counts as still opening, for tls_admit()'s `opening` and for the heap's
// reserve (core/heaptag.h's heap_reserve_opening(), #763): a TLS one (not `plain`) in its DNS
// lookup, connect or handshake (`handshaking`), not yet past its deadline. One whose job is
// stopped (Ctrl-Z) isn't polled, so it may stay in those states long after its deadline; it
// fails at its next poll and no longer holds memory back meanwhile.
bool tls_counts_as_opening(bool plain, bool handshaking, uint64_t now_us, uint64_t deadline_us);

const char *tls_admit(unsigned open, unsigned open_user, unsigned open_root, unsigned opening, tls_use_t use,
                      bool plain, size_t heap_free, size_t heap_largest, size_t ring);

// The session's setup loads the approved roots file from the card (tls/certstore.c): the file
// in one block of its size, `setup` bytes (0: none, or the file goes to the PSRAM pool and takes
// no SRAM, certstore_setup_cost()), with the context and the roots loaded into it beside it: up to
// TLS_SETUP_BASE and TLS_ROOTS_HELD() of the file. The file is freed before the handshake, so it
// needs the larger of that and TLS_HEAP_NEEDED, not both. The context comes first and may take its room
// from the largest block, so the file and TLS_SETUP_MARGIN must fit in that one block together
// (#916); the roots are blocks of some hundred bytes, which fit in holes. NULL if it fits after
// what `opening` connections still need (as tls_admit()), otherwise why not (#760). With `setup` 0
// it admits at once: the rest is then within the TLS_HEAP_NEEDED that tls_admit() already counted.
// So are the roots during the handshake, which end with it: with the starter bundle about 47 KB in
// all, 58 KB for fetch. Only the largest file and fetch's buffer together could need more.
#define TLS_SETUP_MARGIN (16 * 1024)
// The context (0.5 KB) and what loading a root takes for a moment (3.2 KB), with some headroom.
#define TLS_SETUP_BASE (8 * 1024)
// What wolfSSL keeps of the roots of a `file` of PEM text, up to the end of the handshake: about a
// third of it, whatever their keys. Computed for a 32-bit build: 11.1 KB for the 24 roots of
// tools/root-bundle.sh (33 KB), 21.8 KB for 32 with RSA-4096 keys (63 KB, near the largest file).
#define TLS_ROOTS_HELD(file) ((file) / 8 * 3)
const char *tls_admit_setup(unsigned opening, bool plain, size_t setup, size_t heap_free,
                            size_t heap_largest);

// While the clock isn't set, a certificate's dates can't be checked. The system's own connection
// (NTS-KE, the one that sets the clock) goes ahead with dates waived (tls_dates_waived()); any
// other one is refused before it starts, with TLS_CLOCK_NOT_SET, until the time is synced
// (#487, audit F143). A plain connection has no certificate: never refused for this.
#define TLS_CLOCK_NOT_SET "the clock isn't set, so certificates can't be checked; run 'timectl sync'"
const char *tls_admit_clock(tls_use_t use, bool plain, bool clock_set);

// TLS to an IP address isn't supported: wolfSSL checks the host against the certificate's DNS
// names only, so an address could never verify (#490, audit F153; the user's decision: refuse
// it plainly rather than fail inside the handshake). True for a host of only digits and dots
// (an IPv4 address in any of its forms) or with a ':' (IPv6). tls_open() refuses such a
// host with TLS_IP_HOST; a plain connection takes it.
#define TLS_IP_HOST "TLS needs a host name: an IP address can't be checked against the server's " \
                    "certificate"
bool tls_host_is_ip(const char *host);

// Whether verify_cb() lets a certificate date error through, and a root's own dates are ignored
// while loading it: only for TLS_SYSTEM, and only while the clock isn't set or when the
// connection asked for it (`relax`: tls_opts_t.relax_dates, the NTS-KE retry after a refusal on
// dates with the clock unverified, docs/design/time-trust.md §3.2). A TLS_USER or TLS_ROOT
// connection never has dates waived, whatever it asks.
bool tls_dates_waived(tls_use_t use, bool clock_set, bool relax);

#endif
