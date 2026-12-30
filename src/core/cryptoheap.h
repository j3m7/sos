// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// Heap accounting for wolfSSL, wolfCrypt and wolfSSH: every allocation they make goes through
// counting allocators, under the heap tag HEAP_NET (core/heaptag.h), but for an SFTP session's large
// buffers while they are in PSRAM (cryptoheap_alloc_bulk(), below). Not only TLS's: the core's
// own crypto goes through them too (sealing, the boot known-answer tests, sos.hash, making the
// host key), so they're installed in every build (docs/design/build-features.md §4.2).

#ifndef SOS_CRYPTOHEAP_H
#define SOS_CRYPTOHEAP_H

#include <stddef.h>
#include <stdint.h>

// Install the counting allocators. Call once in main(), before wolfCrypt_Init() and any other
// wolfSSL/wolfSSH call.
void cryptoheap_init(void);

// Bytes the libraries hold in SRAM now (malloc_usable_size of each block).
int64_t cryptoheap_in_use(void);

// How many allocations of theirs have failed so far (it wraps). What a library then returns isn't
// always its out-of-memory error, so a caller that must tell compares this before and after.
uint32_t cryptoheap_refused(void);

// One watcher, told the new total after each allocation or reallocation, and the usable size of
// the block it made: TLS keeps each open connection's peak and largest block with it
// (tls/tls.c). NULL: none. Returns the one it replaces.
typedef void (*cryptoheap_watch_fn)(int64_t in_use, size_t block);
cryptoheap_watch_fn cryptoheap_watch(cryptoheap_watch_fn fn);

// Memory for one of an SFTP session's large buffers: a request or a reply with its file data, the
// channel's receive window. From the PSRAM pool if the board has one with room, under HEAP_FILES;
// else, and for less than CRYPTOHEAP_BULK_MIN bytes, as every other allocation of the libraries'.
// Freed as any of theirs (XFREE), which wipes a block of the pool first. Never for keys or a
// session's state (docs/design/psram.md §3.3). Main loop only. wolfSSH's code calls it through
// WOLFSSH_SFTP_BUFFER_MALLOC (config/user_settings.h).
#define CRYPTOHEAP_BULK_MIN 1024u
void *cryptoheap_alloc_bulk(size_t n);

#endif
