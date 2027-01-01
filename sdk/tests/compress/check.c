// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// zlib as a program uses it: packs and unpacks in many ways, and prints what came out. ../compress.sh compares it with the same on a PC.
#ifdef LARGE                    // what a program may define: a length stays what it is in the library
#define _LARGEFILE64_SOURCE 1
#define _FILE_OFFSET_BITS 64
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { N = 36000 };
static unsigned char in[N], packed[N + N / 2], out[N + 1];

// <kind>: words, noise, zeros, or a mixture with matches at the far end of the window
static void fill(int kind) {
    static const char *const words[] = { "alpha ", "beta ", "gamma\n", "a", "compression ", "\xc3\xa9t\xc3\xa9 ", "1234567890" };
    unsigned x = 12345 + (unsigned)kind;
    size_t n = 0;
    while (n < N) {
        x = x * 1103515245u + 12345u;
        unsigned r = x >> 16;
        if (kind == 2) {
            in[n++] = 0;
        } else if (kind == 1 || (kind == 3 && n < 32768)) {
            in[n++] = (unsigned char)r;
        } else if (kind == 3) {
            in[n] = in[n - (32768 - 262)];
            n++;
        } else {
            const char *w = words[r % 7];
            for (; *w && n < N; w++)
                in[n++] = (unsigned char)*w;
        }
    }
}

// Packs all of in[], <step> bytes in and out at a time; how long it got, or the error
static long pack(int level, int bits, int mem, int strategy, unsigned step) {
    z_stream z = { 0 };
    int r = deflateInit2(&z, level, Z_DEFLATED, bits, mem, strategy);
    if (r != Z_OK)
        return r;
    z.next_in = in;
    z.next_out = packed;
    do {
        unsigned left = (unsigned)(N - z.total_in), room = (unsigned)(sizeof packed - z.total_out);
        z.avail_in = left < step ? left : step;
        z.avail_out = room < step ? room : step;
        r = deflate(&z, left <= step ? Z_FINISH : Z_NO_FLUSH);
    } while (r == Z_OK || r == Z_BUF_ERROR);
    long n = (long)z.total_out;
    int e = deflateEnd(&z);
    return r == Z_STREAM_END && e == Z_OK ? n : -100 + r;
}

static int unpack(const unsigned char *from, long n, int bits, unsigned step, unsigned long *got, const char **msg) {
    z_stream z = { 0 };
    int r = inflateInit2(&z, bits);
    z.next_in = (unsigned char *)from;
    z.next_out = out;
    while (r == Z_OK) {
        unsigned long left = (unsigned long)n - z.total_in, room = sizeof out - z.total_out;
        z.avail_in = left < step ? (unsigned)left : step;
        z.avail_out = room < step ? (unsigned)room : step;
        r = inflate(&z, Z_NO_FLUSH);
    }
    *got = z.total_out;
    *msg = z.msg ? z.msg : "-";
    inflateEnd(&z);
    return r;
}

static void *counted(void *count, unsigned n, unsigned size) {
    ++*(int *)count;
    return malloc((size_t)n * size);
}

static void uncounted(void *count, void *p) {
    --*(int *)count;
    free(p);
}

// With an argument: without the many ways, which take most of the time
int main(int argc, char **argv) {
    (void)argv;
    static const int bits[] = { 15, -15, 31, 9, -9 };
    const char *msg;
    unsigned long got;
    printf("%s %d %lx\n", zlibVersion(), (int)sizeof(z_off_t), zlibCompileFlags() & 0xff00);
    for (int kind = argc > 1 ? 4 : 0; kind < 4; kind++) {
        fill(kind);
        printf("%d: crc %08lx adler %08lx\n", kind, crc32(0, in, N), adler32(1, in, N));
        for (int level = 0; level <= 9; level++) {
            int b = bits[level % 5];
            long n = pack(level, b, level % 3 ? 8 : 9, Z_DEFAULT_STRATEGY, level & 1 ? 777 : N * 2);
            int r = unpack(packed, n, b, level & 1 ? 501 : N * 2, &got, &msg);
            printf("  level %d: %ld %08lx, %d %lu %s %d\n", level, n, crc32(0, packed, n > 0 ? (unsigned)n : 0), r, got, msg, memcmp(in, out, N));
        }
        for (int strategy = Z_FILTERED; strategy <= Z_FIXED; strategy++) {
            long n = pack(6, 15, 1, strategy, 4096);
            int r = unpack(packed, n, 47, 4096, &got, &msg);
            printf("  strategy %d: %ld %08lx, %d %lu %d\n", strategy, n, crc32(0, packed, n > 0 ? (unsigned)n : 0), r, got, memcmp(in, out, N));
        }
    }

    // Damaged and cut: an error, and the same one.
    fill(0);
    long n = pack(6, 31, 8, Z_DEFAULT_STRATEGY, 4096);
    for (long at = 0; at < n; at += at < 64 ? 1 : n / 40) {
        packed[at] ^= 0x55;
        int r = unpack(packed, n, 31, 4096, &got, &msg);
        printf("damaged at %ld: %d %lu %s", at, r, got, msg);
        packed[at] ^= 0x55;
        r = unpack(packed, at, 31, 4096, &got, &msg);
        printf("; cut there: %d %lu\n", r, got);
    }

    // The short ways, a dictionary, a gzip header, the sums of two parts, an allocator of the program's own.
    uLongf size = sizeof packed;
    uLong used;
    int r = compress2(packed, &size, in, N, 9);
    printf("compress2 %d %lu of at most %lu\n", r, size, compressBound(N));
    uLongf back = N - 1;
    r = uncompress(out, &back, packed, size);
    printf("uncompress, too little room: %d %lu\n", r, back);
    back = N, used = size;
    r = uncompress2(out, &back, packed, &used);
    printf("uncompress2 %d %lu %lu %d\n", r, back, used, memcmp(in, out, N));
    printf("combined: %d %d\n", crc32_combine(crc32(0, in, 1000), crc32(0, in + 1000, N - 1000), N - 1000) == crc32(0, in, N),
           adler32_combine(adler32(1, in, 1000), adler32(1, in + 1000, N - 1000), N - 1000) == adler32(1, in, N));
    printf("far apart: %08lx %08lx\n", crc32_combine(1, 2, (z_off_t)5 << 32), adler32_combine(1, 2, (z_off_t)5 << 32));

    int count = 0;
    z_stream z = { .zalloc = counted, .zfree = uncounted, .opaque = &count }, copy;
    r = deflateInit2(&z, 9, Z_DEFLATED, 31, 9, Z_DEFAULT_STRATEGY);
    gz_header h = { .name = (Bytef *)"a name", .comment = (Bytef *)"and a comment", .time = 86400, .os = 3, .hcrc = 1 };
    int c = deflateSetHeader(&z, &h);
    printf("header: %d %d, %d blocks\n", r, c, count);
    z.next_in = in, z.avail_in = 5000, z.next_out = packed, z.avail_out = sizeof packed;
    r = deflate(&z, Z_SYNC_FLUSH);
    c = deflateCopy(&copy, &z);
    z.next_in = in + 5000, z.avail_in = 5000;
    int p = deflateParams(&z, 1, Z_HUFFMAN_ONLY), f = deflate(&z, Z_FINISH);
    printf("copied: %d %d %d %d, %lu %08lx, %d blocks\n", r, c, p, f, z.total_out, crc32(0, packed, (unsigned)z.total_out), count);
    r = deflateEnd(&z);
    c = deflateEnd(&copy);
    printf("ended: %d %d, %d blocks\n", r, c, count);
    char name[16] = "", comment[32] = "";
    gz_header g = { .name = (Bytef *)name, .name_max = sizeof name, .comment = (Bytef *)comment, .comm_max = sizeof comment };
    z_stream i = { .next_in = packed, .avail_in = (unsigned)z.total_out, .next_out = out, .avail_out = N };
    r = inflateInit2(&i, 31);
    c = inflateGetHeader(&i, &g);
    f = inflate(&i, Z_FINISH);
    printf("read: %d %d %d, '%s' '%s' %lu %d, %lu %d\n", r, c, f, name, comment, g.time, g.done, i.total_out, memcmp(in, out, 10000));
    inflateEnd(&i);

    z_stream d = { .next_in = in, .avail_in = 300, .next_out = packed, .avail_out = 2000 };
    deflateInit(&d, 9);
    r = deflateSetDictionary(&d, in, 300);
    f = deflate(&d, Z_FINISH);
    printf("dictionary: %d %d %lu %08lx\n", r, f, d.total_out, d.adler);
    z_stream u = { .next_in = packed, .avail_in = (unsigned)d.total_out, .next_out = out, .avail_out = N };
    deflateEnd(&d);
    inflateInit(&u);
    r = inflate(&u, Z_FINISH);
    c = inflateSetDictionary(&u, in, 300);
    f = inflate(&u, Z_FINISH);
    printf("asked for: %d %d %d %lu %d\n", r, c, f, u.total_out, memcmp(in, out, 300));
    inflateEnd(&u);
    printf("errors: %s, %s, %d\n", zError(Z_DATA_ERROR), zError(Z_MEM_ERROR), deflateInit2(&z, 10, Z_DEFLATED, 15, 8, 0));
    return 0;
}
