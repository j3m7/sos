// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// malloc() and its kin, on TLSF's blocks and lists (lib/tlsf): the time of a call doesn't depend on how many blocks there are.
// The heap is what sbrk() gives, and grows by what is needed. All that is kept is in the heap itself, but for two pointers.
//
// A block's memory is behind the word with its size, and its size is always 4 more than a multiple of 8. So the word and the
// memory together are a multiple of 8, and all memory is aligned to 8.

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Of TLSF only what handles blocks: no pools, no printf(). Blocks below 8 MB, which is all the memory there is.
#define TLSF_BLOCKS_ONLY
#ifndef TLSF_SL_LOG2
#define TLSF_SL_LOG2 4
#endif
#define TLSF_FL_MAX 23
#ifndef tlsf_assert
#define tlsf_assert(x) ((void)0)
#endif
#ifndef __GNUC__
#define TLSF_OWN_FLS
static int tlsf_fls(unsigned word) {                    // the highest bit that is set, -1: none
    int zeros;
    __asm__("clz %0, %1" : "=r"(zeros) : "r"(word));
    return 31 - zeros;
}
static int tlsf_ffs(unsigned word) { return tlsf_fls(word & (~word + 1)); }
#endif
#include "../../../lib/tlsf/tlsf.c"

#define OVERHEAD sizeof(size_t)                         // of a block in use: the word with its size
#define SMALLEST (sizeof(block_header_t) - OVERHEAD)    // of its memory: what a free block needs
_Static_assert(sizeof(size_t) == 4 && SMALLEST == 12, "sizes are 8n + 4");

static control_t *lists;            // at the heap's start; NULL: nothing was asked for yet
static block_header_t *end;         // behind the last block, where the heap goes on: in use, of size 0

// A block's size for n bytes, or 0 and ENOMEM.
static size_t size_for(size_t n) {
    if (n >= ((size_t)1 << TLSF_FL_MAX) - 16) {
        errno = ENOMEM;
        return 0;
    }
    return n <= SMALLEST ? SMALLEST : ((n + OVERHEAD + 7) & ~(size_t)7) - OVERHEAD;
}

// An end at `at` or behind it, with its memory aligned. It is the caller's to have this and the word before.
static void set_end(char *memory) {
    end = block_from_ptr(memory);
    end->size = 0;
}

// The heap's start, or a piece of it behind memory that the program took by sbrk() itself: only an end, and nothing before it.
static int begin(void) {
    size_t head = lists ? 0 : sizeof(control_t);
    uintptr_t at = (uintptr_t)sbrk(0);
    if (at == (uintptr_t)-1)
        return -1;
    uintptr_t start = (at + 7) & ~(uintptr_t)7, memory = (start + head + OVERHEAD + 7) & ~(uintptr_t)7;
    if (sbrk((intptr_t)(memory - at)) == (void *)-1)
        return -1;
    if (head) {
        lists = (control_t *)start;
        control_construct(lists);
    }
    set_end((char *)memory);
    return 0;
}

// Memory of `size` bytes at the heap's end: the last block, when it is free, and as much more heap as it takes.
static void *grown(size_t size) {
    if (!lists || (char *)sbrk(0) != (char *)block_to_ptr(end))
        if (begin() < 0)
            return NULL;
    block_header_t *last = block_is_prev_free(end) ? block_prev(end) : NULL;
    if (last && block_size(last) >= size) {             // found() doesn't look at all of a list
        block_remove(lists, last);
        return block_prepare_used(lists, last, size);
    }
    size_t more = size + OVERHEAD - (last ? block_size(last) + OVERHEAD : 0);
    if (sbrk((intptr_t)more) == (void *)-1)
        return NULL;
    char *memory = (char *)block_to_ptr(end) + more;
    if (last)
        block_remove(lists, last);
    else
        last = end;
    block_set_size(last, size);
    block_set_used(last);
    set_end(memory);
    return block_to_ptr(last);
}

// A free block of `size` bytes or more, out of the lists, or NULL. The first few of its own class are looked at, then any of a
// class above it will do. `all`: all of its own class.
static block_header_t *found(size_t size, int all) {
    int fl, sl;
    mapping_insert(size, &fl, &sl);
    block_header_t *b = lists->blocks[fl][sl];
    for (int n = 0; b != &lists->block_null && (all || n < 4); b = b->next_free, n++)
        if (block_size(b) >= size) {
            remove_free_block(lists, b, fl, sl);
            return b;
        }
    return all ? NULL : block_locate_free(lists, size);
}

void *malloc(size_t n) {
    size_t size = size_for(n);
    if (!size)
        return NULL;
    block_header_t *b = lists ? found(size, 0) : NULL;
    if (!b) {
        int e = errno;
        void *p = grown(size);
        if (p)
            return p;
        b = lists ? found(size, 1) : NULL;              // no more heap: whatever fits
        if (!b)
            return NULL;
        errno = e;
    }
    return block_prepare_used(lists, b, size);
}

// A block that is free already is left alone: it is marked so, also after it became part of the one before it, until that
// memory is used again.
void free(void *p) {
    if (!p)
        return;
    block_header_t *b = block_from_ptr(p);
    if (block_is_free(b))
        return;
    block_mark_as_free(b);
    b = block_merge_prev(lists, b);
    b = block_merge_next(lists, b);
    block_insert(lists, b);
}

size_t malloc_usable_size(void *p) { return p ? block_size(block_from_ptr(p)) : 0; }

void *calloc(size_t n, size_t each) {
    if (each && n > SIZE_MAX / each) {
        errno = ENOMEM;
        return NULL;
    }
    void *p = malloc(n * each);
    return p ? memset(p, 0, n * each) : NULL;
}

// Room for `size` bytes where the block is: with the free one behind it, and more heap when that is the last. 0: no.
static int larger(block_header_t *b, size_t size) {
    block_header_t *next = block_next(b);
    size_t have = block_size(b) + (block_is_free(next) ? block_size(next) + OVERHEAD : 0);
    if (have < size) {
        block_header_t *behind = block_is_free(next) ? block_next(next) : next;
        if (behind != end || (char *)sbrk(0) != (char *)block_to_ptr(end) || sbrk((intptr_t)(size - have)) == (void *)-1)
            return 0;
        char *memory = (char *)block_to_ptr(end) + (size - have);
        if (next != end)
            block_remove(lists, next);
        block_set_size(b, size);
        set_end(memory);
        return 1;
    }
    b = block_merge_next(lists, b);
    block_mark_as_used(b);
    return 1;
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
    block_header_t *b = block_from_ptr(p);
    int e = errno;
    if (block_size(b) >= size || larger(b, size)) {
        block_trim_used(lists, b, size);
        return p;
    }
    errno = e;
    void *q = malloc(n);
    if (!q)
        return NULL;
    memcpy(q, p, block_size(b));
    free(p);
    return q;
}

void *memalign(size_t to, size_t n) {
    if (!to || (to & (to - 1))) {
        errno = EINVAL;
        return NULL;
    }
    if (to <= 8)
        return malloc(n);
    size_t size = size_for(n);
    if (!size || to >= (size_t)1 << TLSF_FL_MAX) {
        errno = ENOMEM;
        return NULL;
    }
    char *p = malloc(size + to + sizeof(block_header_t));
    if (!p)
        return NULL;
    char *at = (char *)(((uintptr_t)p + to - 1) & ~(uintptr_t)(to - 1));
    if (at != p) {
        if ((size_t)(at - p) < sizeof(block_header_t))
            at += to;                                   // what is before it must be a block
        block_header_t *b = block_from_ptr(p), *aligned = block_from_ptr(at);
        aligned->size = block_size(b) - (size_t)(at - p);
        block_set_size(b, (size_t)(at - p) - OVERHEAD);
        free(p);
    }
    block_trim_used(lists, block_from_ptr(at), size);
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
