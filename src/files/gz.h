// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// gz: a gzip file's bytes in, the data out, on zlib's inflate (docs/design/archives.md §5.2). Pure
// C, no file layer or SDK: gunzip and zcat (files/gzip.c) feed it what they read from the card;
// tests/test_gz.c and the fuzz target feed it files made by GNU gzip, in pieces of every size.
//
// What it accepts is what GNU gunzip accepts: one gzip member or several one after the other
// (`cat a.gz b.gz > c.gz` gives a's data then b's), each checked by zlib against its CRC-32 and
// length; zero bytes after the last member (block padding) are accepted and reported
// (gz_t.trailing_zeros); anything else after a member that doesn't start another is an error.
// The header's name and date are skipped. Input can come in pieces of any size, from one byte
// up, and output is made into the caller's buffer, never more than it holds per call.

#ifndef SOS_GZ_H
#define SOS_GZ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zlib.h"

// Heap a decoder takes, roughly: zlib's inflate state (~7 KB) and its 32 KB window, under
// HEAP_ZLIB, all taken by gz_init() (zlib takes the window at the first output; gz_init() takes
// it first and lends it then), so a check made at the start covers it (#761). The caller's
// buffers come on top.
#define GZ_HEAP (40u * 1024u)
#define GZ_WINDOW (1u << 15)        // inflate's window for windowBits 15

// The decoder's blocks of GZ_BULK_MIN bytes or more are HEAP_BULK (the PSRAM pool on a board with
// one, psram.md §5): its 32 KB window. Its state (~7 KB) is below it and stays in SRAM. The
// encoder (gzw.c) keeps all of its heap in SRAM: in PSRAM it was much slower (#1125).
#define GZ_BULK_MIN (8u * 1024u)

// The part of GZ_HEAP that must come from SRAM now: the state, and the window too when the PSRAM
// pool can't hold it (heap_bulk_sram()). What a caller's admission check asks for.
size_t gz_heap_sram(void);

typedef enum {
    GZ_MAGIC,       // at the start of a member: its first two bytes (1f 8b) not seen yet
    GZ_MEMBER,      // inside a member (zlib has it)
    GZ_ZEROS,       // in zero bytes after the last member
    GZ_ENDED,       // gz_init_raw(): the data's end was found; nothing more is taken
    GZ_FAILED,      // an error (gz_t.error says which); nothing more is decoded
} gz_state_t;

typedef struct {
    z_stream z;
    gz_state_t state;
    uint8_t magic[2];       // a member's first bytes, until both are seen (GZ_MAGIC)
    uint8_t magic_len;
    bool raw;               // gz_init_raw(): deflate data alone, no gzip header or trailer
    bool inited;            // inflateInit2() succeeded: gz_end() must free it
    bool window_lent;       // `window` is zlib's now (until it frees it)
    void *window;           // GZ_WINDOW bytes, taken by gz_init(), lent to zlib
    uint8_t *pool;          // gz_init_in(): zlib's other memory comes from here, and nothing from the heap
    size_t pool_left;
    bool trailing_zeros;    // zero bytes followed the last member (GNU: "ignoring trailing zeros")
    unsigned members;       // members decoded completely
    uint64_t in_total;      // input bytes taken
    uint64_t out_total;     // output bytes made
    const char *error;      // GZ_FAILED: what is wrong (static text)
} gz_t;

// Start a decoder, with all the heap it takes (GZ_HEAP). False (with g->error set) if there
// wasn't enough. g must stay where it is until gz_end() (zlib is given its address).
bool gz_init(gz_t *g);

// The same for deflate data with no gzip header or trailer (a .zip entry's): one stream, which
// ends in GZ_ENDED with the input after it not taken. Its CRC-32 and length are the caller's to
// check. gz_reset() starts the next stream.
bool gz_init_raw(gz_t *g);

// Either of them, with memory of the caller's and none of the heap: the window (GZ_WINDOW bytes) and a pool for the rest, aligned
// to 8. gz_end() gives nothing back then. "out of memory" if the pool is too small.
bool gz_init_in(gz_t *g, bool raw, void *window, void *pool, size_t pool_len);

// Decode from (*in, *in_len) into out (out_cap bytes, at least 1). Takes input until it has all
// been taken, `out` is full or an error is found; advances *in and *in_len past what it took and
// sets *out_len to the bytes made. Returns false on an error (g->error), and then on every later
// call; the output made before the error was found has been given out by then.
bool gz_feed(gz_t *g, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap,
             size_t *out_len);

// Data held inside zlib, made from input already taken, that a call with no input would give
// out: true while the last call stopped because `out` was full. Call gz_feed() with no input
// until this is false before gz_finish().
bool gz_pending(const gz_t *g);

// The input has ended: true if it ended cleanly (after a whole member, or in trailing zeros),
// false with g->error set if not (in the middle of a member, an empty file, or an earlier error).
bool gz_finish(gz_t *g);

// Start again at the beginning of a new input, keeping the heap gz_init() took (a second pass over
// the same file, #991). False, with nothing changed, if the decoder was never started.
bool gz_reset(gz_t *g);

// Free zlib's state. Safe after a failed gz_init() and more than once.
void gz_end(gz_t *g);

// gunzip's output name for the input `name` (a path or a bare name): "<x>.gz" gives "<x>", and
// "<x>.tgz" gives "<x>.tar", the suffix matched in any case (".GZ" too), and <x> not empty.
// False for any other name ("unknown suffix") or if the result doesn't fit in `out` (size `n`).
bool gz_output_name(const char *name, char *out, size_t n);

// zlib's allocator for SOS (Z_SOLO has none of its own): the heap, under HEAP_ZLIB. Also for
// deflate (gzip).
void *gz_zalloc(void *opaque, unsigned items, unsigned size);
void gz_zfree(void *opaque, void *p);

#endif
