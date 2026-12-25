// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_HEAP_H
#define SOS_HEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The heap, shared by both cores: its figures (for `mem` and for deciding whether there's room
// for something big, such as a TLS connection), read safely while the other core allocates.
typedef struct {
    size_t total;       // the whole heap
    size_t used;        // allocated now
    size_t arena;       // taken from the heap by malloc so far (falls when the top goes back)
} heap_info_t;

heap_info_t heap_info(void);

// Has free() give the top of the arena back once two pages (8 KB) are free there, for newlib's
// 128 KB. malloc never joins a free top with the room above the arena: a request gets one or the
// other (core/heapwalk.h), so what stays in the top splits the largest free piece. Giving it back
// moves sbrk's end, a fixed few steps under the lock free() holds. Once, at boot.
void heap_init(void);

// Bytes not allocated (total - used), inside malloc's arena or beyond it. Fragmentation can
// make the largest single block smaller: heap_largest_free().
size_t heap_free(void);

// The largest single malloc() that would succeed now (#687): the biggest free chunk, or what the
// top and the room above it give, whichever is more (core/heapwalk.h's
// heap_largest_request()). Not a walk: about 130 reads of newlib's lists under the allocator's
// lock, a few microseconds. Never more than the truth; with a C library other than the newlib 4
// layout it's built for, heap_free(). For something that needs one block of n bytes later on
// (a TLS handshake's largest buffer), where malloc() itself would only say so then.
size_t heap_largest_free(void);

// What a TLS handshake needs free (docs/tls.md): buffers a shell keeps for as long as it likes
// (the editor's text, the pager's window, `| more`'s capture, the rings of a chain) leave this
// much (heaptag.h's heap_alloc_reserved()), so SSH logins and HTTPS keep working (#541).
#define HEAP_RESERVE (64 * 1024)

// The allocator's totals and the heap's end, taken together under its lock, for the `heap-sum`
// health check: mallinfo()'s bytes in use, free and the arena, and sbrk(0). Allocates nothing.
typedef struct {
    size_t used, free, arena;
    uintptr_t end;
} heap_snapshot_t;
void heap_snapshot(heap_snapshot_t *out);

// malloc's lock is held, by either core. For core 0 after it has reset core 1 (core/core1.c).
bool heap_lock_held(void);

#endif
