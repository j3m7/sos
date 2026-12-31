// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Float conversions on core 1: see lua_fp.h. Checked against newlib 4.6.0's objects
// (docs/design/lua-arena.md §5.3): what _svfprintf_r(), _strtod_l() and what they call reach
// outside the state they are given is the four allocator functions, __errno() and
// __assert_func(), and nothing else writable.

#include "lua/lua_fp.h"

#include <errno.h>
#include <reent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico.h"

#include "core/core1.h"
#include "core/core1_statics.h"
#include "core/core1_user.h"
#include "lua/lua_fp_pool.h"
#include "script/script_bridge.h"

// What the library holds at once is bounded: it keeps each size of block it has used for the next
// conversion, and no numeral (LUA_NUMERAL_MAX) or precision (99) asks for more of them. The most
// found is 5,448 bytes, over a few hundred thousand conversions chosen to be hard (in an
// emulator; docs/design/lua-arena.md §5.3). Running out would be an assertion in the library.
#define LUA_FP_RESERVE 8192

typedef struct {
    struct _reent reent;
    lua_fp_pool_t pool;
    _Alignas(8) uint8_t reserve[LUA_FP_RESERVE];
} lua_fp_t;

// Both every script's: Python uses the wrappers below too, and Lua's own part is out of its reach.
CORE1_STATIC_SCRIPT static lua_fp_t *volatile fp;       // the running script's; NULL while none runs
CORE1_STATIC_SCRIPT static size_t last_peak;
// For a boxed task without such a state: Python's maths. Among the scripts' statics, which are cleared
// before each script: the last one's error number is not the next one's to read.
CORE1_STATIC_SCRIPT static int core1_errno;

size_t lua_fp_size(void) {
    return sizeof(lua_fp_t);
}

void lua_fp_begin(void *mem) {
    lua_fp_t *f = mem;
    // Relocations that take no bytes: without the link's --wrap options, which would leave the
    // library on core 0's heap with no other sign, these names don't exist and the link fails.
    __asm__ volatile(".reloc ., R_ARM_NONE, __real__malloc_r\n\t"
                     ".reloc ., R_ARM_NONE, __real__calloc_r\n\t"
                     ".reloc ., R_ARM_NONE, __real__realloc_r\n\t"
                     ".reloc ., R_ARM_NONE, __real__free_r\n\t"
                     ".reloc ., R_ARM_NONE, __real___errno");
    memset(&f->reent, 0, sizeof(f->reent));
    _REENT_INIT_PTR_ZEROED(&f->reent);
    lua_fp_pool_init(&f->pool, f->reserve, sizeof(f->reserve));
    fp = f;
}

void lua_fp_end(void) {
    if (fp)
        last_peak = fp->pool.peak;
    fp = NULL;
}

void lua_fp_forget(void) {
    fp = NULL;
}

size_t lua_fp_peak(void) {
    const lua_fp_t *f = fp;             // core 1's word: looked at before it is followed
    return f && script_host_owns(f, sizeof(*f)) ? f->pool.peak : last_peak;
}

int sos_lua_snprintf(char *restrict out, size_t cap, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf_r(&fp->reent, out, cap, fmt, ap);
    va_end(ap);
    return n;
}

double sos_lua_fp_strtod(const char *restrict s, char **restrict end) {
    return _strtod_r(&fp->reent, s, end);
}

// --- the library's calls, sent here by the link ----------------------------------------------------

void *__real__malloc_r(struct _reent *r, size_t n);
void *__real__calloc_r(struct _reent *r, size_t n, size_t size);
void *__real__realloc_r(struct _reent *r, void *p, size_t n);
void __real__free_r(struct _reent *r, void *p);
int *__real___errno(void);
void *__wrap__malloc_r(struct _reent *r, size_t n);
void *__wrap__calloc_r(struct _reent *r, size_t n, size_t size);
void *__wrap__realloc_r(struct _reent *r, void *p, size_t n);
void __wrap__free_r(struct _reent *r, void *p);
int *__wrap___errno(void);

// A task without privilege can't read the core's number, and only core 1 has such a task.
static inline bool on_core1(void) {
    return core1_is_user() || get_core_num() == 1;
}

// The running script's state, for its own code; NULL for anybody else's on core 1. In a place a script runs beside the
// privileged code of others, and `fp` is a word the script can change: such code never follows it.
static lua_fp_t *own_fp(void) {
#ifdef CORE1_USER
    if (!core1_is_user())
        return NULL;
#endif
    return fp;
}

// The script's pool when `r` is its state. Core 0's calls carry the global one; they don't look at
// `fp` at all, which core 1 writes.
static lua_fp_pool_t *pool_of(const struct _reent *r) {
    if (!on_core1())
        return NULL;
    lua_fp_t *f = own_fp();
    return f && r == &f->reent ? &f->pool : NULL;
}

void *__wrap__malloc_r(struct _reent *r, size_t n) {
    lua_fp_pool_t *p = pool_of(r);
    return p ? lua_fp_pool_alloc(p, n) : __real__malloc_r(r, n);
}

void *__wrap__calloc_r(struct _reent *r, size_t n, size_t size) {
    lua_fp_pool_t *p = pool_of(r);
    if (!p)
        return __real__calloc_r(r, n, size);
    size_t all;
    if (__builtin_mul_overflow(n, size, &all))
        return NULL;
    void *b = lua_fp_pool_alloc(p, all);
    if (b)
        memset(b, 0, all);
    return b;
}

void *__wrap__realloc_r(struct _reent *r, void *old, size_t n) {
    lua_fp_pool_t *p = pool_of(r);
    if (!p)
        return __real__realloc_r(r, old, n);
    if (old && lua_fp_pool_usable(old) >= n)
        return old;
    void *b = lua_fp_pool_alloc(p, n);
    if (b && old) {
        memcpy(b, old, lua_fp_pool_usable(old));
        lua_fp_pool_free(p, old);
    }
    return b;
}

void __wrap__free_r(struct _reent *r, void *b) {
    lua_fp_pool_t *p = pool_of(r);
    if (p)
        lua_fp_pool_free(p, b);
    else
        __real__free_r(r, b);
}

int *__wrap___errno(void) {
    if (!on_core1())
        return __real___errno();
    lua_fp_t *f = own_fp();
    if (f)
        return &f->reent._errno;
#ifdef CORE1_USER
    return core1_is_user() ? &core1_errno : __real___errno();   // others share the library's, as strtol() writes it
#else
    const core1_kind_t *k = core1_kind();       // others share the library's, as strtol() writes it
    return k && k->boxed ? &core1_errno : __real___errno();
#endif
}
