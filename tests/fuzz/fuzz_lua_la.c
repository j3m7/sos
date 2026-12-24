// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.la (src/lua/lua_la.c) as any script can call it (#1134). The input is a program over eight
// slots that hold tables, floats vectors, matrices or other values: it makes and fills them, puts
// one inside another, drops them, and calls every function of the library and floats' metamethods
// with them. So a call meets rows that are short, shared, missing or of mixed kinds, elements in a
// table's hash part, one object as several arguments, ranges and sizes at the integers' ends, and
// wrong types.
//
// The functions go through Lua's internals, past its own checks: the sanitizers are the oracle.
// After each operation every object is walked.
//
// Input: [mode][ticks before a stop, 0: none], then operations: [what][slot]... (step() below).
// Bounded: OPS_MAX operations, matrices of ROWS_MAX rows, MEM_MAX bytes, TICKS_MAX stop checks.
// FLA_DEBUG=1 prints each operation and its error.

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"

#include "fuzz.h"
#include "lua/lua_la.h"

#define SLOTS 8
#define OPS_MAX 64
#define ROWS_MAX 12
#define MEM_MAX (128u * 1024u)          // a script's on the Pico 2 W
#define TICKS_MAX 4096u

typedef struct {
    size_t used;
    bool collect;                       // fail each growth once: a full collection first
    unsigned at;                        // or only the at-th from here on (0: none)
    bool failed;
    bool uncapped;                      // MEM_MAX doesn't hold: the harness's own growth
} mem_t;

static mem_t mem;
static unsigned ticks, stop_after;
static const char *called;               // the function the operation called, for FLA_DEBUG
static const uint8_t *in;
static size_t left;

static unsigned byte(void) {
    return fuzz_byte(&in, &left);
}

// lua_core1.c's stop check: ends the call, as Ctrl-C does.
void sos_lua_match_tick(lua_State *L);
void sos_lua_match_tick(lua_State *L) {
    ticks++;
    if (ticks >= TICKS_MAX || (stop_after && ticks >= stop_after))
        luaL_error(L, "interrupted");
}

static void *alloc(void *ud, void *p, size_t osize, size_t nsize) {
    mem_t *m = ud;
    size_t old = p ? osize : 0;         // without a block, osize is the kind of object
    if (nsize == 0) {
        free(p);
        m->used -= old;
        return NULL;
    }
    if (nsize > old) {
        if (!m->failed && (m->collect || (m->at && --m->at == 0))) {
            m->failed = true;
            return NULL;
        }
        m->failed = false;
        if (!m->uncapped && m->used - old + nsize > MEM_MAX)
            return NULL;
    }
    void *q = realloc(p, nsize);
    if (!q)
        abort();
    m->used = m->used - old + nsize;
    return q;
}

// --- values -------------------------------------------------------------------------------------

static lua_Number number(unsigned b) {
    static const lua_Number odd[] = {0.0, -0.0, 1e300, -1e-300, HUGE_VAL, -HUGE_VAL,
                                     (lua_Number)NAN, 0.5};
    return b >= 0xf8 ? odd[b - 0xf8] : ((lua_Number)b - 100.0) / 7.0;
}

// An index, a size or a range's end: mostly small, else at an edge.
static lua_Integer integer(void) {
    static const lua_Integer edge[] = {
        LUA_MAXINTEGER, LUA_MAXINTEGER - 1, LUA_MININTEGER, LUA_MININTEGER + 1, INT_MAX,
        (lua_Integer)INT_MAX + 1, INT_MIN, (lua_Integer)UINT_MAX, (lua_Integer)UINT_MAX + 1,
        (lua_Integer)UINT_MAX + 2, 100000, 100001, 8192, 8193, 16777216, 16777217,
    };
    unsigned b = byte();
    if (b < 0xc0)
        return (lua_Integer)(b % (b & 1 ? 8 : 14)) + 1;
    if (b < 0xe0)
        return (lua_Integer)(b & 31) - 16;
    if (b < 0xf0)
        return (lua_Integer)byte() * 41;
    return edge[b - 0xf0];
}

// Something that isn't a table or floats, for an element or an argument.
static void push_scalar(lua_State *L) {
    unsigned b = byte();
    switch (b % 12) {
    case 0:  lua_pushnil(L); break;
    case 1:  lua_pushliteral(L, "3"); break;
    case 2:  lua_pushboolean(L, 1); break;
    case 3:
    case 4:
    case 5:
    case 6:  lua_pushinteger(L, integer()); break;
    default: lua_pushnumber(L, number(byte())); break;
    }
}

// The slots are the array part of the table at stack index 1.
static void push_slot(lua_State *L, unsigned s) {
    lua_rawgeti(L, 1, (lua_Integer)(s % SLOTS) + 1);
}

static void set_slot(lua_State *L, unsigned s) {      // pops the value
    lua_rawseti(L, 1, (lua_Integer)(s % SLOTS) + 1);
}

static void push_call(lua_State *L, const char *fn) { // the library is at stack index 2
    lua_getfield(L, 2, fn);
}

static void push_floats(lua_State *L, lua_Integer n) {
    push_call(L, "floats");
    lua_pushinteger(L, n);
    lua_call(L, 1, 1);
}

// n numbers from the input, as a table made one of the ways scripts make them, or as floats.
static void push_vector(lua_State *L, unsigned how, int n) {
    if (how % 4 == 3) {
        push_floats(L, n);
        for (int i = 1; i <= n; i++) {
            lua_pushnumber(L, number(byte()));
            lua_seti(L, -2, i);
        }
        return;
    }
    lua_createtable(L, how % 4 == 0 ? n : 0, 0);
    for (int k = 1; k <= n; k++) {
        int i = how % 4 == 2 ? n + 1 - k : k;       // from the end: the hash part
        unsigned b = byte();
        if (b & 1)
            lua_pushinteger(L, (lua_Integer)(b % 13));
        else
            lua_pushnumber(L, number(b));
        lua_rawseti(L, -2, i);
    }
}

// --- calls --------------------------------------------------------------------------------------

// What each function takes: v a vector or matrix (a slot), i an integer, c a number, and after
// a '+' the pairs that may follow.
static const struct {
    const char *name, *args;
} calls[] = {
    {"lu", "vi+v"},      {"solve", "vivv"},     {"sub", "viicv+cvcv"},
    {"comb", "viicv+cvcvcvcvcvcvcvcv"},         {"gather", "vcvvvi"},
    {"gdot", "cvvviv+v"},                       {"mv", "vvviii+vvvvvvvvvvvvvvvv"},
    {"getcol", "vviii"}, {"setcol", "vivii"},   {"floats", "i"},
};

static void push_args(lua_State *L, const char *args) {
    int extra = 0;
    for (const char *a = args; *a; a++) {
        if (*a == '+') {
            extra = (int)(byte() % 18) + 1;         // so many more of them
            continue;
        }
        if (extra && --extra == 0)
            break;
        unsigned b = byte();
        if (b >= 0xf8)                              // the wrong type, now and then
            push_scalar(L);
        else if (*a == 'i')
            lua_pushinteger(L, integer());
        else if (*a == 'c')
            lua_pushnumber(L, number(byte()));
        else
            push_slot(L, b);
    }
}

// A floats metamethod, straight from the metatable (getmetatable(f).__index), on anything.
static void push_meta(lua_State *L, unsigned which) {
    static const char *const names[] = {"__index", "__newindex", "__len"};
    push_floats(L, 1);
    lua_getmetatable(L, -1);
    lua_getfield(L, -1, names[which % 3]);
    lua_replace(L, -3);
    lua_pop(L, 1);
}

// One operation, protected: an error is an answer like any other.
static int step(lua_State *L) {
    unsigned op = byte(), s = byte();
    luaL_checkstack(L, 40, NULL);
    switch (op % 16) {
    case 0:                                         // a vector
        push_vector(L, op >> 4, (int)(byte() % (ROWS_MAX + 2)));
        set_slot(L, s);
        break;
    case 1: {                                       // a matrix held by its slot only
        int n = (int)(s >> 3) % ROWS_MAX + 1, m = n + (int)(byte() % 4) - 1;
        unsigned how = op >> 4;                     // rows of the kind how % 4; 12-15: mixed
        lua_createtable(L, how & 4 ? 0 : n, 0);
        for (int i = 1; i <= n; i++) {
            push_vector(L, how >= 12 ? byte() : how, m);
            lua_rawseti(L, -2, i);
        }
        set_slot(L, s);
        break;
    }
    case 2:                                         // empty, or floats of any size
        if (op & 16)
            push_floats(L, integer());
        else
            lua_createtable(L, (int)(op >> 5), 0);
        set_slot(L, s);
        break;
    case 3:                                         // slot[i] = another slot
        push_slot(L, s);
        lua_pushinteger(L, integer());
        push_slot(L, s >> 3);
        lua_settable(L, -3);
        break;
    case 4:                                         // slot[i] = a scalar
        push_slot(L, s);
        lua_pushinteger(L, integer());
        push_scalar(L);
        lua_settable(L, -3);
        break;
    case 5:                                         // a slot = another's element
        push_slot(L, s);
        lua_pushinteger(L, integer());
        lua_gettable(L, -2);
        set_slot(L, s >> 3);
        break;
    case 6:                                         // drop or share
        if (op & 16)
            push_slot(L, s >> 3);
        else
            lua_pushnil(L);
        set_slot(L, s);
        break;
    case 7:                                         // a metatable, which sos.la doesn't consult
        push_slot(L, s);
        if (lua_type(L, -1) != LUA_TTABLE)
            break;
        lua_createtable(L, 0, 1);
        push_slot(L, s >> 3);
        lua_setfield(L, -2, "__index");
        if (op & 48) {
            lua_pushstring(L, op & 16 ? "kv" : "v");
            lua_setfield(L, -2, "__mode");
        }
        lua_setmetatable(L, -2);
        break;
    case 8:                                         // a metamethod
        push_meta(L, op >> 4);
        push_slot(L, s);
        push_scalar(L);
        push_scalar(L);
        lua_call(L, 3, 1);
        break;
    default: {                                      // the library; lu and solve more often
        unsigned c = byte() % (op % 16 >= 13 ? 2u : (unsigned)(sizeof(calls) / sizeof(calls[0])));
        called = calls[c].name;
        push_call(L, called);
        int base = lua_gettop(L);
        push_args(L, calls[c].args);
        if (byte() & 1)
            mem.at = byte() % 8 + 1;                // a collection at one place in the call
        lua_call(L, lua_gettop(L) - base, LUA_MULTRET);
        if (lua_gettop(L) >= base) {                // a result is kept: indx, floats
            lua_settop(L, base);
            set_slot(L, s);
        }
        break;
    }
    }
    return 0;
}

// Every key and value of every object the slots reach, two levels down (a matrix's rows).
static int walk(lua_State *L) {
    luaL_checkstack(L, 10, NULL);
    int depth = (int)lua_tointeger(L, 2);
    lua_pushnil(L);
    while (lua_next(L, 1)) {
        lua_Number n = lua_tonumber(L, -1);         // reads the value, whatever it is
        (void)n;
        if (lua_type(L, -1) == LUA_TTABLE && depth > 0) {
            lua_pushcfunction(L, walk);
            lua_pushvalue(L, -2);
            lua_pushinteger(L, depth - 1);
            lua_call(L, 2, 0);
        }
        lua_pop(L, 1);
    }
    return 0;
}

// The library, and slots that most calls can use as they are: a vector as a table and as floats,
// a matrix of each, row numbers, an empty table and a vector in a hash part. The last is empty.
static int set_up(lua_State *L) {
    enum { N = 8 };
    lua_createtable(L, SLOTS, 0);
    lua_la_push(L);
    for (unsigned s = 0; s < SLOTS - 1; s++) {
        if (s == 2 || s == 3) {
            lua_createtable(L, N, 0);
            for (int i = 1; i <= N; i++) {
                if (s == 3)
                    push_floats(L, N);
                else
                    lua_createtable(L, N, 0);
                for (int j = 1; j <= N; j++) {
                    lua_pushnumber(L, (lua_Number)((i * i * 7 + j * j * j * 3 + i * j) % 11) + 0.5);
                    lua_seti(L, -2, j);
                }
                lua_rawseti(L, -2, i);
            }
        } else if (s == 1) {
            push_floats(L, N);
        } else {
            lua_createtable(L, s == 0 || s == 4 ? N : 0, 0);
            for (int i = N; s != 5 && i >= 1; i--) {
                lua_pushinteger(L, s == 4 ? N + 1 - i : i);
                lua_rawseti(L, -2, i);
            }
        }
        set_slot(L, s);
    }
    return 2;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int debug = -1;
    if (debug < 0)
        debug = getenv("FLA_DEBUG") != NULL;
    in = data;
    left = size;
    mem = (mem_t){0};
    unsigned mode = byte();
    unsigned stop = byte();
    lua_State *L = lua_newstate(alloc, &mem, 1);
    if (!L)
        abort();
    lua_pushcfunction(L, set_up);
    if (lua_pcall(L, 0, 2, 0) != LUA_OK)
        abort();
    if (mode & 4)
        lua_gc(L, LUA_GCGEN);
    for (int i = 0; i < OPS_MAX && left; i++) {
        ticks = 0;
        stop_after = stop;
        // Lua grows its stack with collections off, so a failure there isn't tried again: grown
        // before the allocator starts to fail. One input in four collects at every
        // growth, the others where a call's input says. A program may have filled the memory: this
        // growth is the harness's, so the cap doesn't hold for it.
        mem.collect = false;
        mem.uncapped = true;
        if (!lua_checkstack(L, 200))
            abort();
        mem.uncapped = false;
        mem.collect = (mode & 3) == 3;
        lua_pushcfunction(L, step);
        lua_pushvalue(L, 1);
        lua_pushvalue(L, 2);
        called = NULL;
        int r = lua_pcall(L, 2, 0, 0);
        mem.at = 0;
        if (debug)
            printf("%s: %s\n", called ? called : "(set up)", r == LUA_OK ? "ok" : lua_tostring(L, -1));
        lua_settop(L, 2);
        lua_pushcfunction(L, walk);
        lua_pushvalue(L, 1);
        lua_pushinteger(L, 2);
        (void)lua_pcall(L, 2, 0, 0);
        lua_settop(L, 2);
        if (mode & 8)
            lua_gc(L, LUA_GCCOLLECT);
    }
    lua_close(L);
    if (mem.used)
        abort();
    return 0;
}
