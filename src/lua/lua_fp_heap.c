// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Float conversions on the Pico 2 W, where a script shares core 0's heap: see lua_fp.h. The library
// asserts that its allocations succeed, and an assertion resets the board. So it never sees one fail:
// the allocator below leaves the conversion instead, by longjmp(), and the script gets "not enough
// memory". What the library held then would be lost with its state, so every block it takes is in a
// list: after such an end, and when the script ends, all of them are freed.

#include "lua/lua_fp.h"

#include <reent.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"

typedef struct block {
    struct block *next;
    uint32_t size;                      // without this head
} block_t;
_Static_assert(sizeof(block_t) == 8, "blocks stay aligned to 8");

typedef struct {
    struct _reent reent;
    block_t *blocks;                    // what the library holds: it keeps most for the next conversion
    size_t held;                        // their bytes, heads too
    jmp_buf out;                        // the way out of the conversion that runs
} lua_fp_t;

static lua_fp_t *volatile fp;           // the running script's; NULL while none runs

size_t lua_fp_size(void) {
    return sizeof(lua_fp_t);
}

static void start_over(lua_fp_t *f) {
    for (block_t *b = f->blocks, *next; b; b = next) {
        next = b->next;
        heap_release(HEAP_LUA, b);
    }
    f->blocks = NULL;
    f->held = 0;
    memset(&f->reent, 0, sizeof(f->reent));
    _REENT_INIT_PTR_ZEROED(&f->reent);
}

void lua_fp_begin(void *mem) {
    lua_fp_t *f = mem;
    // As in lua_fp.c: without the link's --wrap options these names don't exist, and the link fails.
    __asm__ volatile(".reloc ., R_ARM_NONE, __real__malloc_r\n\t"
                     ".reloc ., R_ARM_NONE, __real__calloc_r\n\t"
                     ".reloc ., R_ARM_NONE, __real__realloc_r\n\t"
                     ".reloc ., R_ARM_NONE, __real__free_r");
    f->blocks = NULL;
    start_over(f);
    fp = f;
}

void lua_fp_end(void) {
    lua_fp_t *f = fp;
    fp = NULL;
    if (f)
        start_over(f);
}

int sos_lua_snprintf(char *restrict out, size_t cap, const char *restrict fmt, ...) {
    lua_fp_t *f = fp;
    if (setjmp(f->out)) {
        start_over(fp);
        lua_fp_no_memory();
    }
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf_r(&f->reent, out, cap, fmt, ap);
    va_end(ap);
    return n;
}

double sos_lua_fp_strtod(const char *restrict s, char **restrict end) {
    lua_fp_t *f = fp;
    if (setjmp(f->out)) {
        start_over(fp);
        lua_fp_no_memory();
    }
    return _strtod_r(&f->reent, s, end);
}

// --- the library's calls, sent here by the link ----------------------------------------------------

void *__real__malloc_r(struct _reent *r, size_t n);
void *__real__calloc_r(struct _reent *r, size_t n, size_t size);
void *__real__realloc_r(struct _reent *r, void *p, size_t n);
void __real__free_r(struct _reent *r, void *p);
void *__wrap__malloc_r(struct _reent *r, size_t n);
void *__wrap__calloc_r(struct _reent *r, size_t n, size_t size);
void *__wrap__realloc_r(struct _reent *r, void *p, size_t n);
void __wrap__free_r(struct _reent *r, void *p);

// The script's, when `r` is its state. Core 0's calls carry the global one: for them `fp` is only compared.
static lua_fp_t *script_of(const struct _reent *r) {
    lua_fp_t *f = fp;
    return f && r == &f->reent ? f : NULL;
}

// The most a script's conversions hold, as on the Plus 2 W (lua_fp.c), where no conversion needed all of it.
#define LUA_FP_MOST 8192u

// Doesn't return when there is no memory. It may come out of the heap's reserve: Lua would collect its garbage before
// it gave up there, which can't be done from inside a conversion, and a script full of garbage would fail for a few
// hundred bytes.
static void *take(lua_fp_t *f, size_t n) {
    block_t *b = n <= LUA_FP_MOST - sizeof(*b) && f->held + sizeof(*b) + n <= LUA_FP_MOST
                     ? heap_alloc(HEAP_LUA, sizeof(*b) + n) : NULL;
    if (!b)
        longjmp(f->out, 1);
    *b = (block_t){.next = f->blocks, .size = (uint32_t)n};
    f->blocks = b;
    f->held += sizeof(*b) + n;
    return b + 1;
}

static void give(lua_fp_t *f, void *p) {
    if (!p)
        return;
    block_t *b = (block_t *)p - 1;
    for (block_t **at = &f->blocks; *at; at = &(*at)->next)
        if (*at == b) {
            *at = b->next;
            f->held -= sizeof(*b) + b->size;
            heap_release(HEAP_LUA, b);
            return;
        }
}

void *__wrap__malloc_r(struct _reent *r, size_t n) {
    lua_fp_t *f = script_of(r);
    return f ? take(f, n) : __real__malloc_r(r, n);
}

void *__wrap__calloc_r(struct _reent *r, size_t n, size_t size) {
    lua_fp_t *f = script_of(r);
    if (!f)
        return __real__calloc_r(r, n, size);
    size_t all;
    if (__builtin_mul_overflow(n, size, &all))
        all = SIZE_MAX;                 // take() refuses it
    return memset(take(f, all), 0, all);
}

void *__wrap__realloc_r(struct _reent *r, void *old, size_t n) {
    lua_fp_t *f = script_of(r);
    if (!f)
        return __real__realloc_r(r, old, n);
    size_t had = old ? ((const block_t *)old - 1)->size : 0;
    if (old && had >= n)
        return old;
    void *p = take(f, n);
    if (old) {
        memcpy(p, old, had);
        give(f, old);
    }
    return p;
}

void __wrap__free_r(struct _reent *r, void *p) {
    lua_fp_t *f = script_of(r);
    if (f)
        give(f, p);
    else
        __real__free_r(r, p);
}
