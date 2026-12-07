// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// gzw: one gzip member through zlib's deflate. See gzw.h.
//
// zlib (windowBits 12 + 16 by default, gzw.h) writes the member: a header with no name and the date 0 (no
// deflateSetHeader() call), the deflate data, and the CRC-32 and length trailer. This file only
// hands it the input and the room, and turns "no progress possible" (Z_BUF_ERROR, a call with
// nothing to do) into success.

#include "files/gzw.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "files/gz.h"

static bool fail(gzw_t *w, const char *why) {
    w->error = why;
    return false;
}

// deflate's allocator. Its match search reads the window, prev and head at scattered places
// (deflate.c's longest_match), so those stay in SRAM: in PSRAM each step missed the cache and
// gzip ran about 1.6 times slower on a Pico Plus 2 W (#1125). deflateInit2()'s ZALLOCs
// (deflate.c): the state (1, sizeof(deflate_state)), the window (w_size, 2 * sizeof(Byte)), prev
// (w_size, sizeof(Pos)), head (hash_size, sizeof(Pos)) and the pending buffer (lit_bufsize,
// LIT_BUFS), which it writes and reads in order. Size 2 is the three search tables; the rest go
// by gz_zalloc()'s rule (HEAP_BULK from GZ_BULK_MIN: the pending buffer, not the state).
// test_gzw_psram checks the exact bytes that land in the pool (GZW_BULK_FOR()), so a zlib that
// asks differently fails there.
static void *gzw_zalloc(void *opaque, unsigned items, unsigned size) {
    if (size != 2)
        return gz_zalloc(opaque, items, size);
    if (items > SIZE_MAX / size)
        return NULL;
    return heap_alloc(HEAP_ZLIB, (size_t)items * size);
}

bool gzw_init(gzw_t *w, int level) {
    memset(w, 0, sizeof(*w));
    w->z.zalloc = gzw_zalloc;
    w->z.zfree = gz_zfree;
    if (level < 1 || level > 9)
        return fail(w, "bad level");
    if (deflateInit2(&w->z, level, Z_DEFLATED, gzw_window_bits() + 16, gzw_mem_level(),
                     Z_DEFAULT_STRATEGY) != Z_OK)
        return fail(w, "out of memory");
    w->inited = true;
    return true;
}

void gzw_end(gzw_t *w) {
    if (w->inited)
        deflateEnd(&w->z);
    w->inited = false;
}

bool gzw_feed(gzw_t *w, const uint8_t **in, size_t *in_len, bool last, uint8_t *out,
              size_t out_cap, size_t *out_len) {
    *out_len = 0;
    if (w->error)
        return false;
    if (!w->inited)
        return fail(w, "not started");
    if (w->done)
        return *in_len ? fail(w, "input after the end") : true;
    w->z.next_in = *in;
    w->z.avail_in = *in_len > UINT_MAX ? UINT_MAX : (uInt)*in_len;
    w->z.next_out = out;
    w->z.avail_out = out_cap > UINT_MAX ? UINT_MAX : (uInt)out_cap;
    uInt in_before = w->z.avail_in, out_before = w->z.avail_out;
    // With all the input given at once, Z_FINISH may need several calls (one per full `out`).
    bool finish = last && in_before == *in_len;
    int r = deflate(&w->z, finish ? Z_FINISH : Z_NO_FLUSH);
    size_t took = in_before - w->z.avail_in;
    *in += took;
    *in_len -= took;
    w->in_total += took;
    *out_len = out_before - w->z.avail_out;
    w->out_total += *out_len;
    if (r == Z_STREAM_END) {
        w->done = true;
        return true;
    }
    if (r == Z_OK || r == Z_BUF_ERROR)      // Z_BUF_ERROR: nothing to do, not an error
        return true;
    return fail(w, r == Z_MEM_ERROR ? "out of memory" : "deflate failed");
}

bool gzw_done(const gzw_t *w) {
    return w->done;
}

// Does `name` (length `len`) end in `suffix` (any case) after at least one character that isn't
// the end of a directory?
static bool ends_in(const char *name, size_t len, const char *suffix) {
    size_t n = strlen(suffix);
    return len > n && name[len - n - 1] != '/' && !strcasecmp(name + len - n, suffix);
}

bool gzw_has_gz_suffix(const char *name) {
    size_t len = strlen(name);
    return ends_in(name, len, ".gz") || ends_in(name, len, ".tgz");
}

bool gzw_output_name(const char *name, char *out, size_t n) {
    size_t len = strlen(name);
    if (!len || name[len - 1] == '/' || gzw_has_gz_suffix(name))
        return false;
    int w = snprintf(out, n, "%s.gz", name);
    return w >= 0 && (size_t)w < n;
}
