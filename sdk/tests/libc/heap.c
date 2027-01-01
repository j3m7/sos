// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// heap.c [<rounds> [<calls>] | spoil]: the library's heap, for tests/libc.sh. First as every program has it; then a second one with its insides
// open, in memory of this test's: random calls in heaps that are soon full, in one of 3.5 MB, and with memory taken in between by
// sbrk(). After each call the whole heap is looked at, and what is in each block.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MUST(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// A block freed twice, at once, after it became part of the one before it or behind it: ignored.
static void twice(void) {
    char *x = malloc(40), *y = malloc(40), *z = malloc(40), *last = malloc(40);
    free(y); free(y);
    free(x); free(y); free(x);
    free(z); free(z); free(y);
    char *a = malloc(40), *b = malloc(40), *c = malloc(40);
    MUST(a && b && c && a != b && b != c && a != c && a != last && b != last && c != last);
    char *big = aligned_alloc(256, 100);
    MUST(big && !((uintptr_t)big & 255));
    free(big); free(big);
    free(a); free(b); free(c); free(last);
}

static void *more(size_t n) { return sbrk((intptr_t)n); }   // the program's own memory, for a heap larger than any block

static char *room;
static size_t at, top;
void *room_sbrk(intptr_t n) {
    if (n < 0 || (size_t)n > top - at) {
        errno = ENOMEM;
        return (void *)-1;
    }
    at += n;
    return room + at - n;
}

#define malloc h_malloc
#define free h_free
#define calloc h_calloc
#define realloc h_realloc
#define memalign h_memalign
#define aligned_alloc h_aligned_alloc
#define posix_memalign h_posix_memalign
#define malloc_usable_size h_usable
#define __sbrk room_sbrk
#define __refused h_refused
#define __sos_use h_use
#include "../../libc/heap/heap.c"
struct __sos_use h_use;
void h_refused(uint32_t to) { (void)to; }
#undef malloc
#undef free

static uint32_t seed;
static uint32_t rnd(uint32_t n) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    return seed % n;
}

enum { BLOCKS = 200 };
static struct { unsigned char *p, c; size_t n; } mine[BLOCKS];
static struct block *first;         // of the heap, when it is in one piece

// Every list has what belongs in it, every free block is in one, and no two of them are neighbours.
static void whole(void) {
    unsigned listed = 0, seen = 0;
    for (unsigned l = 0; l < LISTS; l++) {
        MUST((some[l >> 5] >> (l & 31) & 1) == (lists[l] != NULL));
        struct block **from = &lists[l];
        for (struct block *b = lists[l]; b; from = &b->next, b = b->next, listed++) {
            struct block *next = AT(b, SIZE(b));
            MUST(b->link == ODD(from) && list_of(SIZE(b)) == l && (b->size & 7) == FREE && SIZE(b) >= SMALLEST);
            MUST(!(next->size & FREE) && next->size & BEFORE_FREE && next->before == b);
        }
    }
    if (!first)
        return;
    struct block *b = first;
    for (; SIZE(b); b = AT(b, SIZE(b)))
        seen += b->size & FREE;
    MUST(b == end && MEMORY(end) == room + at && seen == listed);
    size_t used = 0;
    for (b = first; SIZE(b); b = AT(b, SIZE(b)))
        used += b->size & FREE ? 0 : SIZE(b);
    MUST(h_use.now == used && h_use.most >= used && h_use.most <= at);
}

static void holds(int i, size_t n) {
    unsigned char *p = mine[i].p, c = mine[i].c;
    for (size_t k = 0; k < n; k += k < 64 ? 1 : 61)
        MUST(p[k] == c);
    MUST(!n || p[n - 1] == c);
}

// What `ps` and `time` are told, also when the heap is in several pieces: what is in use now, and the most after any call. In a
// realloc() that moves a block both are in use for a moment, which only `most` has seen.
static size_t highest_seen;
static void told(void) {
    size_t used = 0;
    for (int i = 0; i < BLOCKS; i++)
        used += mine[i].p ? h_usable(mine[i].p) + 4 : 0;
    if (used > highest_seen)
        highest_seen = used;
    MUST(h_use.now == used && h_use.most >= highest_seen);
}

// Blocks that were freed, some to be freed once more. Not those whose memory the program got again since.
static char *gone[32];

static void got(int i, void *p, size_t n) {
    for (int k = 0; k < 32; k++)
        if (gone[k] > (char *)p - 4 && gone[k] - 4 < (char *)p + h_usable(p))
            gone[k] = NULL;
    MUST(!((uintptr_t)p & 7) && h_usable(p) >= n && (char *)p >= room && (char *)p + h_usable(p) <= room + at);
    mine[i].p = p;
    mine[i].n = n;
    mine[i].c = rnd(256);
    memset(p, mine[i].c, n);
}

static void again(size_t size) {
    top = size;
    at = rnd(9);
    memset(lists, 0, sizeof lists);
    memset(some, 0, sizeof some);
    memset(mine, 0, sizeof mine);
    memset(gone, 0, sizeof gone);
    memset(&h_use, 0, sizeof h_use);
    highest_seen = 0;
    end = first = NULL;
}

// `shift`: how much larger the blocks are. `between`: the program calls sbrk() too.
static void walk(size_t size, int shift, int between, int calls) {
    unsigned none = 0, moved = 0;
    again(size);
    size_t start = at;
    struct { char *p; size_t n; } its[40];      // the program's own pieces, which stay as they are
    int pieces = 0;
    while (calls--) {
        int i = rnd(BLOCKS), what = rnd(20);
        size_t n = (rnd(10) ? rnd(200) : rnd(4) ? rnd(3000) : rnd(20000)) << shift;
        if (between && pieces < 40 && !rnd(50)) {
            size_t piece = 1 + rnd(40);
            char *p = room_sbrk(piece);
            if (p != (char *)-1) {
                memset(p, 0x5A, piece);
                its[pieces].p = p;
                its[pieces++].n = piece;
            }
        }
        if (!mine[i].p) {
            size_t to = (size_t)1 << rnd(13);
            void *p;
            errno = 0;
            if (what < 12) p = h_malloc(n);
            else if (what < 15) p = h_calloc(n, 1);
            else p = h_memalign(to, n);
            if (p) {
                MUST(errno == 0 && (what < 15 || !((uintptr_t)p & (to - 1))));
                if (what >= 12 && what < 15)
                    for (size_t k = 0; k < n; k++) MUST(!((char *)p)[k]);
                got(i, p, n);
            } else {
                MUST(errno == ENOMEM);
                none++;
            }
            if (!first && end && !between)
                first = BLOCK(((uintptr_t)room + start + 15) & ~(uintptr_t)7);
        } else if (what < 11) {
            n += !n;
            void *p = h_realloc(mine[i].p, n);
            if (p) {
                moved += p != mine[i].p;
                mine[i].p = p;
                holds(i, n < mine[i].n ? n : mine[i].n);
                got(i, p, n);
            } else {
                none++;
                holds(i, mine[i].n);
            }
        } else {
            holds(i, mine[i].n);
            h_free(mine[i].p);
            gone[rnd(32)] = (char *)mine[i].p;
            mine[i].p = NULL;
        }
        whole();
        told();
        if (!rnd(4)) {
            h_free(gone[rnd(32)]);
            whole();
            told();
        }
    }
    for (int i = 0; i < BLOCKS; i++) {
        if (mine[i].p)
            holds(i, mine[i].n);
        h_free(mine[i].p);
        whole();
    }
    MUST(!h_use.now && h_use.most >= highest_seen);
    while (pieces--)
        for (size_t k = 0; k < its[pieces].n; k++)
            MUST(its[pieces].p[k] == 0x5A);
    MUST(!first || (first->size & FREE && AT(first, SIZE(first)) == end));      // one free block, the whole heap
    printf("%u bytes%s: right%s%s\n", (unsigned)size, between ? ", sbrk() between" : "", none ? ", some calls got nothing" : "",
           moved ? ", some blocks moved" : "");
}

// What random calls seldom come to.
static void places(void) {
    // No more heap, and the one block that fits is behind four of its list that don't.
    again(1 << 16);
    char *fits = h_malloc(68), *small[6];
    first = BLOCK(fits);
    for (int i = 0; i < 6; i++) {
        MUST(h_malloc(20));
        small[i] = h_malloc(60);
    }
    MUST(h_malloc(20) && list_of(SIZE(BLOCK(fits))) == list_of(SIZE(BLOCK(small[0]))));
    h_free(fits);
    for (int i = 0; i < 6; i++)
        h_free(small[i]);
    top = at;
    errno = 7;
    MUST(h_malloc(68) == fits && errno == 7);
    whole();
    errno = 0;
    MUST(!h_malloc(68) && errno == ENOMEM);
    // Of two free blocks of one list the smaller, so that the larger is there for who needs it.
    again(1 << 16);
    char *less = h_malloc(1100);
    first = BLOCK(less);
    MUST(h_malloc(20));
    char *more = h_malloc(1200);
    MUST(h_malloc(20) && list_of(SIZE(BLOCK(less))) == list_of(SIZE(BLOCK(more))));
    h_free(less);
    h_free(more);
    top = at;
    MUST(h_malloc(1090) == less && h_malloc(1190) == more);
    whole();
    // The last block grows where it is, with a free one before it, and with one behind it.
    again(1 << 16);
    char *a = h_malloc(100), *b = h_malloc(100);
    first = BLOCK(a);
    h_free(a);
    MUST(h_realloc(b, 5000) == b);
    whole();
    a = h_malloc(3000);
    h_free(a);
    MUST(h_realloc(b, 9000) == b);
    whole();
    h_free(b);
    whole();
    MUST(first->size & FREE && AT(first, SIZE(first)) == end);
    // A block freed twice, when what the list keeps in a free block lies where its size was.
    again(1 << 16);
    a = h_malloc(100), b = h_malloc(40);
    first = BLOCK(a);
    h_free(a);
    h_free(b);
    MUST(h_malloc(92) == a);
    h_free(b);
    whole();
    puts("places: right");
}

// Sizes that can't be, also as sums and products that would go round.
static void sizes(void) {
    again(3 << 20);
    void *p = h_malloc(10), *q = NULL;
    static const size_t far[] = { SIZE_MAX, SIZE_MAX - 3, SIZE_MAX - 4, SIZE_MAX - 7, SIZE_MAX - 11, SIZE_MAX - 16, SIZE_MAX / 2, SIZE_MAX / 2 + 1,
                                  (size_t)1 << 31, (size_t)1 << 24, ((size_t)1 << 24) - 1, ((size_t)1 << 24) - 16, (size_t)3 << 20 };
    for (unsigned i = 0; i < sizeof far / sizeof *far; i++) {
        size_t n = far[i];
        errno = 0; MUST(!h_malloc(n) && errno == ENOMEM);
        errno = 0; MUST(!h_realloc(p, n) && errno == ENOMEM);
        errno = 0; MUST(!h_calloc(n, 1) && errno == ENOMEM);
        errno = 0; MUST(!h_calloc(n, 3) && errno == ENOMEM);
        errno = 0; MUST(!h_memalign(64, n) && errno == ENOMEM);
        errno = 5; MUST(h_posix_memalign(&q, 64, n) == ENOMEM && errno == 5 && !q);
        whole();
    }
    for (int to = 24; to < 32; to++) { errno = 0; MUST(!h_memalign((size_t)1 << to, 8) && errno == ENOMEM); }
    errno = 0; MUST(!h_memalign(24, 8) && errno == EINVAL);
    MUST(h_posix_memalign(&q, 2, 8) == EINVAL && !h_calloc(1 << 16, 1 << 16) && h_usable(p) >= 10);
    puts("sizes: right");
}

// Two neighbours of 9 MB, which are more than the largest block when both are free. Only with memory for it.
static void large(void) {
    room = more((20 << 20) + 7);
    if (room == (char *)-1)
        return;
    room = (char *)(((uintptr_t)room + 7) & ~(uintptr_t)7);
    again(20 << 20);
    char *a = h_malloc(9 << 20), *b = h_malloc(9 << 20);
    MUST(a && b && h_malloc(10));
    first = BLOCK(a);
    h_free(a);
    h_free(b);
    whole();
    MUST(h_malloc(15 << 20) == a);
    whole();
    puts("18 MB free: right");
}

// A program that wrote past a block: it is ended at the first use of what it spoiled.
static void spoil(void) {
    char *a = malloc(100), *b = malloc(100), *c = malloc(100);
    free(b);
    for (int i = 25; i < 30; i++)
        ((uintptr_t *)a)[i] = (uintptr_t)a | 1;
    free(c);
    puts("not noticed");
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "spoil")) {
        spoil();
        return 0;
    }
    int rounds = argc > 1 ? atoi(argv[1]) : 1, calls = argc > 2 ? atoi(argv[2]) : 2500;
    twice();
    room = malloc((7 << 20) / 2 + 16);
    MUST(room);
    for (int r = 1; r <= rounds; r++) {
        seed = r * 2654435761u;
        walk(3000, 0, 0, calls);
        walk(20000, 0, 0, calls);
        walk(60000, 0, 1, calls);
        walk(300000, 0, 0, calls);
        walk((7 << 20) / 2, 5, 0, calls);
    }
    places();
    sizes();
    free(room);
    large();
    twice();
    puts("a block freed twice: right");
    return 0;
}
