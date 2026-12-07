// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_HEAPTAG_H
#define SOS_HEAPTAG_H

#include <stdbool.h>
#include <stddef.h>

// Heap use by feature, for `mem`: malloc and friends with a tag naming what the memory is for.
// Each tag keeps the bytes it holds now and the most it has held. A block is counted at the size
// malloc really gave it (malloc_usable_size), so freeing needs no size and blocks carry no
// header; malloc's own bookkeeping per block isn't counted. Pure C, safe from both cores.
typedef enum {
    HEAP_NET,       // SSH and TLS: all of wolfSSL/wolfSSH, session buffers, certificates, SFTP files.
                    // Named "ssh/tls".
                    // wolfCrypt's hooks don't say who asks, so its other users count here too,
                    // network or not: card encryption, sealed records, passwords, the RNG
    HEAP_LUA,       // the script's state, its source and core 1's stack
    HEAP_EDIT,      // the editor's text, the pager's, and the shell's pipeline buffers
    HEAP_FILES,     // ls, cat, cp, format, sd check, sha256sum, gunzip's buffers
    HEAP_HTTP,      // http requests
    HEAP_TIME,      // NTS time sync
    HEAP_PING,      // ping runs
    HEAP_WIFI,      // network names a scan heard, while an SSID question wants them for Tab
    HEAP_HEALTH,    // `health full`: the RAM test's blocks and the image hash's context
    HEAP_ZLIB,      // zlib's state and window: gunzip, zcat (files/gz.h), gzip (files/gzw.h)
    HEAP_SHELL,     // the SSH sessions' shells, allocated at login (docs/design/ssh-detach.md),
                    // and the console's password shell and held output while a command is held
                    // behind its lock (shell/console_hold.h), and a running script's state
                    // (shell/script.h)
    HEAP_MAIL,      // a mail command's session: the IMAP parser and buffers (src/mail/)
    HEAP_DIRTABLE,  // the directory tables (files/dirtable.h): a cache, given back under pressure
    HEAP_CHAT,      // wall and chat's message ring, while chat is in use (chat/chat.h)
    HEAP_TAGS
} heap_tag_t;

// Like malloc, calloc(1, n), realloc and free. A block must be resized and released under the
// tag it was allocated with. heap_realloc() to 0 bytes releases and returns NULL.
void *heap_alloc(heap_tag_t tag, size_t n);
void *heap_zalloc(heap_tag_t tag, size_t n);
void *heap_realloc(heap_tag_t tag, void *p, size_t n);
// The same, but NULL (nothing allocated, p kept) when the heap would then have less than
// HEAP_RESERVE (core/heap.h) free: for buffers a shell keeps open-ended (#541). A growing block
// needs room for all of its new size (it may move, and both are held while it copies). A host build
// without core/heap.c always has room (heap_free() is weak here), unless a test provides it.
void *heap_alloc_reserved(heap_tag_t tag, size_t n);
void *heap_realloc_reserved(heap_tag_t tag, void *p, size_t n);
// The room those leave: HEAP_RESERVE, and HEAP_RESERVE more for each TLS connection still
// opening (#763). tls_admit() let each of those in on 64 KB of its own that its handshake has yet
// to take, so a buffer or a script that grows meanwhile mustn't count on it. Set by the TLS
// layer (tls.c) whenever a connection opens, gets through its handshake or closes.
void heap_reserve_opening(unsigned n);
size_t heap_reserve(void);
// The part of heap_reserve() for those connections (0 with none opening): what an admission
// with a keep of its own adds to it, so it doesn't take their room either (#914).
size_t heap_reserve_opening_share(void);
void heap_release(heap_tag_t tag, void *p);
// Memory was refused somewhere: the directory tables give theirs back at the next main-loop poll
// (docs/design/dir-table.md §3.5). heap_alloc_reserved() and heap_realloc_reserved() call it for
// every tag but HEAP_DIRTABLE; Lua's allocator calls it itself (core 1). One atomic
// store, safe from either core and from interrupts; nothing in a build without the tables.
void heap_pressure(void);
// The directory tables give their memory back now rather than at the next poll, so they are never
// the reason a job is refused (docs/design/dir-table.md §3.5). Only on core 0's main loop: on core
// 1 or in an interrupt handler it raises pressure and they go at the next poll (#1088); while a
// table is in use (a build or a lookup, inside a FatFs call) dirtable_poll() keeps the pressure
// for after it. Nothing in a build without the tables.
void heap_reclaim(void);
// An admission's test: true if heap_free() is at least `need`; if it isn't, heap_reclaim() and
// look again. True in a host build without core/heap.c.
bool heap_admits(size_t need);
// heap_alloc_reserved() and heap_realloc_reserved() that, when refused, heap_reclaim() and try
// once more, so on core 0's main loop the directory tables are never the reason they fail (#1081,
// #1088); anywhere else the second try finds what the first did. A refused realloc leaves p as
// it was.
void *heap_alloc_or_reclaim(heap_tag_t tag, size_t n);
void *heap_realloc_or_reclaim(heap_tag_t tag, void *p, size_t n);
char *heap_strdup(heap_tag_t tag, const char *s);

const char *heap_tag_name(heap_tag_t tag);
bool heap_tag_built(heap_tag_t tag);        // false: its feature is left out of this build, so
                                            // `mem` and Lua's sos.mem() don't list it
size_t heap_tag_used(heap_tag_t tag);       // bytes held now
size_t heap_tag_peak(heap_tag_t tag);       // the most held at once since boot

#endif
