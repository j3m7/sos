// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// malloc() and its kin, by TLSF's method (two-level segregated fit, M. Masmano and others, 2004): the free blocks are in lists by
// size, a bit for each list says whether it has any, and a block knows its neighbours. So the time of a call doesn't depend on how
// many blocks there are. The heap is what sbrk() gives, and grows by what is needed.
//
// A block's size is a multiple of 8, with the word that holds it; its memory is behind that word, aligned to 8. What is before
// the word belongs to the block before, which has its own address there while it is free.

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "use.h"

#define FREE 1u
#define BEFORE_FREE 2u
struct block {
    struct block *before;       // only while that is free
    size_t size;                // and FREE, BEFORE_FREE
    struct block *next;         // while it is free: the next of its list,
    uintptr_t link;             // and the address of what points here, made odd
};
// `link` can come to lie where an earlier block had its size. Odd, that still reads as free: see free().
#define ODD(pointer) ((uintptr_t)(pointer) | FREE)
#define SIZE(b) ((b)->size & ~7u)
#define AT(b, n) ((struct block *)((char *)(b) + (n)))
#define MEMORY(b) ((void *)((char *)(b) + 8))
#define BLOCK(p) ((struct block *)((char *)(p) - 8))
#define SMALLEST 16u
#define LARGEST (1u << 24)      // as much memory as the chip can address: no block in use is larger

// The lists: one for each multiple of 8 up to 16 << STEPS, then 1 << STEPS for each power of two.
#define STEPS 2
#define LISTS ((24 - STEPS - 2) << STEPS)
static struct block *lists[LISTS];
static uint32_t some[(LISTS + 31) / 32];
static struct block *end;       // behind the last block, where the heap goes on: in use, of size 0

// `n` bytes more are in use. The address is taken once: the compiler would make it anew for each word.
#define MORE(n) do { uint32_t *u = &__sos_use.now, sum = *u + (uint32_t)(n); *u = sum; if (sum > u[1]) u[1] = sum; } while (0)
#define LESS(n) (__sos_use.now -= (uint32_t)(n))

static int highest(uint32_t word) {         // bit that is set
#ifdef __GNUC__
    return 31 - __builtin_clz(word);
#else
    int zeros;
    __asm__("clz %0, %1" : "=r"(zeros) : "r"(word));
    return 31 - zeros;
#endif
}

static unsigned list_of(size_t size) {
    if (size < 16u << STEPS)
        return size >> 3;
    if (size >= LARGEST)                    // several that became one; malloc() looks at sizes in its own list
        return LISTS - 1;
    int e = highest(size);
    return ((unsigned)(e - STEPS - 2) << STEPS) + ((size >> (e - STEPS)) & ((1u << STEPS) - 1));
}

// Nothing that large can be had.
static void *too_much(void) {
    errno = ENOMEM;
    __refused(UINT32_MAX);
    return NULL;
}

// A block's size for n bytes, or 0 and ENOMEM.
static size_t size_for(size_t n) {
    if (n > LARGEST - 16) {
        too_much();
        return 0;
    }
    return n <= SMALLEST - 4 ? SMALLEST : (n + 4 + 7) & ~7u;
}

static void damaged(void) {
    write(2, "the heap is damaged\n", 20);
    abort();
}

// Out of its list. A program that writes past a block can have spoiled `link`: then it ends here, or by a fault when that isn't
// an address of its own, before anything is written there.
static void take(struct block *b) {
    struct block *next = b->next;
    if (*(struct block **)(b->link - FREE) != b)
        damaged();
    *(struct block **)(b->link - FREE) = next;
    if (next) {
        next->link = b->link;
        return;
    }
    unsigned l = (unsigned)(b->link - (uintptr_t)lists) / sizeof *lists;
    if (l < LISTS)                          // it was the only one
        some[l >> 5] &= ~(1u << (l & 31));
}

// `size` bytes at b become free, with the free ones beside them.
static void give(struct block *b, size_t size) {
    if (b->size & BEFORE_FREE) {
        b = b->before;
        take(b);
        size += SIZE(b);
    }
    struct block *next = AT(b, size);
    if (next->size & FREE) {
        take(next);
        size += SIZE(next);
        next = AT(b, size);
    }
    b->size = size | FREE;
    next->before = b;
    next->size |= BEFORE_FREE;
    unsigned l = list_of(size);
    struct block *first = lists[l];
    b->next = first;
    b->link = ODD(&lists[l]);
    lists[l] = b;
    if (first)
        first->link = ODD(&b->next);
    else
        some[l >> 5] |= 1u << (l & 31);
}

// The `have` bytes at b, in no list, are in use from here on, but for what is behind the first `size` of them.
static void *use(struct block *b, size_t have, size_t size) {
    size_t before = b->size & BEFORE_FREE;
    if (have - size >= SMALLEST) {
        b->size = size | before;
        b = AT(b, size);
        b->size = 0;
        give(b, have - size);
        return MEMORY(AT(b, -(ptrdiff_t)size));
    }
    b->size = have | before;
    AT(b, have)->size &= ~BEFORE_FREE;
    return MEMORY(b);
}

// The heap's end moves on, so that b, the last block, has `size` bytes, or NULL. What was at b is in no list.
static int further(struct block *b, size_t size) {
    if (__sbrk((intptr_t)(size - (size_t)((char *)end - (char *)b))) == (void *)-1)
        return 0;
    if (end->size & BEFORE_FREE)
        take(end->before);
    b->size = size | (b == end || b->size & FREE ? 0 : b->size & BEFORE_FREE);
    end = AT(b, size);
    end->size = 0;
    return 1;
}

static int at_end(void) { return end && __sbrk(0) == MEMORY(end); }

static int silent;             // malloc() doesn't tell SOS what was refused: realloc() does

static void *grown(size_t size) {
    if (!at_end()) {                        // the first call, or the program took memory by sbrk() itself
        uintptr_t at = (uintptr_t)__sbrk(0), memory = (at + 8 + 7) & ~(uintptr_t)7;
        if (at == (uintptr_t)-1 || __sbrk((intptr_t)(memory - at)) == (void *)-1)
            return NULL;
        end = BLOCK(memory);
        end->size = 0;
    }
    struct block *last = end->size & BEFORE_FREE ? end->before : end;
    size_t have = (size_t)((char *)end - (char *)last);
    if (have >= size) {                     // malloc() doesn't look at all of a list
        take(last);
        return use(last, have, size);
    }
    return further(last, size) ? MEMORY(last) : NULL;
}

void *malloc(size_t n) {
    size_t size = size_for(n);
    if (!size)
        return NULL;
    unsigned l = list_of(size);
    void *p;
    struct block *b = NULL, *c = lists[l];
    for (int looked = 0; c && looked < 4; c = c->next, looked++)    // the smallest of these that will do
        if (SIZE(c) >= size && (!b || SIZE(c) < SIZE(b))) {
            b = c;
            if (SIZE(c) == size)
                break;
        }
    if (b)
        goto found;
    l++;                                    // of the lists behind it any block will do
    uint32_t bits = ~0u << (l & 31);
    for (l >>= 5; l < sizeof some / sizeof *some; l++, bits = ~0u)
        if ((bits &= some[l])) {
            b = lists[(l << 5) + highest(bits & -bits)];
            goto found;
        }
    int e = errno;
    p = grown(size);
    if (p) {
        MORE(SIZE(BLOCK(p)));
        return p;
    }
    for (b = lists[list_of(size)]; b; b = b->next)      // no more heap: whatever fits
        if (SIZE(b) >= size) {
            errno = e;
            goto found;
        }
    if (!silent)
        __refused(0);
    return NULL;
found:
    take(b);
    p = use(b, SIZE(b), size);
    MORE(SIZE(BLOCK(p)));
    return p;
}

// A block that is free already is left alone. It says so also when it has become part of the one before it, until that memory
// is used again.
void free(void *p) {
    if (!p)
        return;
    struct block *b = BLOCK(p);
    if (b->size & FREE)
        return;
    size_t size = SIZE(b);
    LESS(size);
    b->size |= FREE;
    give(b, size);
}

size_t malloc_usable_size(void *p) { return p ? SIZE(BLOCK(p)) - 4 : 0; }

void *calloc(size_t n, size_t each) {
    if (each && n > SIZE_MAX / each)
        return too_much();
    void *p = malloc(n * each);
    return p ? memset(p, 0, n * each) : NULL;
}

void *realloc(void *p, size_t n) {
    if (!p)
        return malloc(n);
    if (!n) {
        free(p);
        return NULL;
    }
    size_t size = size_for(n);
    if (!size)
        return NULL;
    struct block *b = BLOCK(p);
    size_t have = SIZE(b), had = have;
    if (have < size) {
        struct block *next = AT(b, have);
        size_t more = next->size & FREE ? SIZE(next) : 0;
        if (have + more < size) {
            int e = errno, last = AT(next, more) == end && at_end();
            if (last && further(b, size)) {
                MORE(size - had);
                return p;
            }
            errno = e;
            silent = last;
            void *q = malloc(n);
            silent = 0;
            if (!q) {
                if (last)                   // with more memory it grows where it is, which takes less than a second block
                    __refused((uint32_t)(uintptr_t)MEMORY(AT(b, size)));
                return NULL;
            }
            memcpy(q, p, have - 4);
            free(p);
            return q;
        }
        take(next);
        have += more;
    }
    use(b, have, size);
    MORE(SIZE(b) - had);
    return p;
}

void *memalign(size_t to, size_t n) {
    if (!to || (to & (to - 1))) {
        errno = EINVAL;
        return NULL;
    }
    if (to <= 8)
        return malloc(n);
    size_t size = size_for(n);
    if (!size)
        return NULL;
    if (to >= LARGEST)
        return too_much();
    char *p = malloc(size + to);              // a block of 8 more: at worst p is 8 bytes behind such an address
    if (!p)
        return NULL;
    char *at = (char *)(((uintptr_t)p + to - 1) & ~(uintptr_t)(to - 1));
    size_t have = SIZE(BLOCK(p));
    if (at != p) {
        if ((size_t)(at - p) < SMALLEST)
            at += to;                       // what is before it must be a block
        size_t gap = (size_t)(at - p);
        have -= gap;
        BLOCK(at)->size = have;
        BLOCK(p)->size = gap | (BLOCK(p)->size & BEFORE_FREE);
        free(p);
    }
    use(BLOCK(at), have, size);
    LESS(have - SIZE(BLOCK(at)));
    return at;
}

void *aligned_alloc(size_t to, size_t n) { return memalign(to, n); }

int posix_memalign(void **p, size_t to, size_t n) {
    if (to < sizeof(void *) || (to & (to - 1)))
        return EINVAL;
    int e = errno;
    void *got = memalign(to, n);
    errno = e;
    if (!got)
        return ENOMEM;
    *p = got;
    return 0;
}
