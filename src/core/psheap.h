// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PSHEAP_H
#define SOS_PSHEAP_H

#include <stdbool.h>
#include <stddef.h>

// The PSRAM pool (docs/design/psram.md §4.6): TLSF (lib/tlsf) over one region, given at boot.
// Callers use core/heaptag.h's heap_alloc_in() and friends, which count tags and fall back to
// SRAM; this is the pool underneath.
//
// - TLSF's control block (its bitmaps and list heads, about 3 KB) is in SRAM, here; only the
//   blocks are in the region, so a call touches the region only at the headers it uses.
// - Blocks are 8-byte aligned on the board, as newlib's malloc gives (TLSF alone gives 4 on a
//   32-bit build): through tlsf_memalign(), which trims its gap back to the free lists, so a
//   block costs at most a header and the alignment's slack more (docs/design/psram.md §7).
// - One lock around each call (psheap_lock_enter/exit: core/psheap_board.c's recursive mutex;
//   none in a host test). The allocation calls walk no list, so the time they hold the lock is
//   bounded; psheap_largest_block(), psheap_check() and psheap_stretch_with() walk the whole pool: for
//   `health`, and when a request found no room.
// - Pure C: the host tests run it over an ordinary buffer.

// Set the pool up over [base, base + size). False (no pool) if the region is too small or
// misaligned. Once: a second call is refused.
bool psheap_init(void *base, size_t size);
bool psheap_ready(void);

// Is p inside the pool's region? The test is against the bounds given at init, so a pointer into
// the uncached window, or anywhere else, is not the pool's.
bool psheap_owns(const void *p);

// malloc and free. NULL for 0 bytes, more than the pool, or when the pool can't give n.
void *psheap_alloc(size_t n);
// The same from the end of the free block it finds, not its start, for a large block that comes and
// goes (a script's arena): the small blocks that last, taken from the start, then don't end up
// behind it and split the pool. It can serve what psheap_alloc() can, and the hole that one of the
// same size left.
void *psheap_alloc_top(size_t n);
// Whether it would serve n bytes now: exact, where psheap_largest_free() is a lower bound.
bool psheap_top_fits(size_t n);
void psheap_free(void *p);
// The bytes a block really has (at least what was asked for).
size_t psheap_usable(const void *p);
// Grow or shrink p where it is: p, or NULL (p untouched) when it can't grow in place. n > 0.
void *psheap_resize_in_place(void *p, size_t n);

// Figures. size: the bytes the pool manages; used_bytes: the usable bytes of the blocks held, with
// TLSF's per-block header; free_bytes: size - used (some of it headers and gaps a request
// can't use).
size_t psheap_size(void);
size_t psheap_used_bytes(void);
size_t psheap_free_bytes(void);
// The largest request that surely succeeds now, from the free lists' bitmaps (O(1)): a lower
// bound, never more than the truth, as heap_largest_free() promises for SRAM.
size_t psheap_largest_free(void);
// The largest free block's size, by walking the whole pool: for `health`, not for admissions.
size_t psheap_largest_block(void);
// How long the free stretch would be if `p` were freed, by walking the pool as well. 0: it isn't a block of it.
size_t psheap_stretch_with(const void *p);
// Would a request for n bytes fit in such a stretch, wherever it has to begin in it?
bool psheap_fits_with(const void *p, size_t n);
// TLSF's consistency checks over the free lists and the whole pool: true when both pass.
bool psheap_check(void);

// The lock around each call, core/psheap_board.c's: a recursive mutex shared by both cores. The
// pool defines weak no-ops for the host tests.
void psheap_lock_enter(void);
void psheap_lock_exit(void);
bool psheap_lock_held(void);            // by either core

#if defined(SOS_PSHEAP_RESET)
// Host tests only (SOS_PSHEAP_RESET, tests/CMakeLists.txt): forget the pool, so the next
// psheap_init() starts afresh.
void psheap_reset_for_test(void);
#endif

#endif
