// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.la: dense linear algebra on Lua tables (docs/lua.md, "Linear algebra").
//
// For scripts that solve large systems: an airfoil's panel method and boundary layer (sos-apps
// foil), a vortex lattice. Lua's arithmetic costs about 5 us a multiply-add on the board, so a
// 400 by 400 LU factorization (21 million of them) takes two minutes in Lua. These functions do
// the same loops in C.
//
// The arithmetic is the Lua expression each function documents, in the same order, so a script
// gets the same bits as its own Lua code would (and this file is compiled with -ffp-contract=off
// so the compiler can't fuse a multiply and an add). A script can keep its Lua version as the
// fallback where sos.la isn't there and test against it.
//
// Vectors and matrix rows are Lua tables of numbers, indexed from 1, or single-precision vectors
// (floats(n), below); a matrix is a table of rows. Access to tables is raw (no metamethods).
// Results are stored as Lua floats.
//
// Single precision: a script with big systems can keep them in floats(n) vectors, which take 4
// bytes an element instead of a table's 9 and are computed with the RP2350's hardware
// single-precision unit; doubles go through the DCP coprocessor's routines, which cost about a
// hundred cycles an operation. When a function's result goes to a floats vector (a matrix of them
// for lu() and solve(); src for gdot(); each d for mv()), every operand and coefficient is
// rounded to single precision first and each operation is a single-precision one, in the order
// the Lua shows.
// Otherwise the arithmetic is the Lua's, in doubles, as above, whatever the operands. Numbers
// are read straight from the table's array part (Lua 5.5's layout, lobject.h and ltable.h): through the C API
// (lua_rawgeti per element) these loops would be only two to three times faster than Lua. An
// element outside the array part (a table filled out of order, or grown past its last resize)
// is read and written through the C API instead, at that speed, so any table works. The
// exception is lu() and solve(), which need each row's first n elements in its array part, as
// table.create(n) makes it ("row 3 isn't an array of 161 numbers" otherwise).
//
// Every loop checks for a stop (sos_lua_match_tick, lua_core1.c): lu() and solve() at each row
// of each pass, mv() at each row, the others every TICK_EVERY elements, so Ctrl-C ends any of
// them. After an error or a stop, the arguments a function changes are left part-way.

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#include "lua/lua_port.h"

#include "lauxlib.h"
#include "lua.h"

// Lua's internals, for the array part's layout. The pinned Lua (lib/lua) is the one these are
// written against; tests/test_lua_la.c checks tables made every way a script makes them.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wcast-align"
#include "lobject.h"
#include "ltable.h"
#pragma GCC diagnostic pop

#include "lua/lua_la.h"

#define MAX_N 100000                    // lu() and solve(): far above what memory holds
#define TICK_EVERY 8192u                // elements between stop checks

// A vector argument: its table, or its floats; where it is on the stack for the C API's slower
// path; and what error messages call it: argument #argno, or row `row` of it.
typedef struct {
    Table *t;                           // NULL for floats
    float *f;
    lua_Integer fn;                     // floats: how many
    int arg;                            // stack index
    int argno;                          // the argument it is, or whose row it is
    lua_Integer row;                    // 0, or the row of argument #argno it is
} vec_t;

// "argument #2", or "row 3 of argument #2", for error messages.
static const char *vname(lua_State *L, const vec_t *v) {
    if (v->row == 0)
        return lua_pushfstring(L, "argument #%d", v->argno);
    return lua_pushfstring(L, "row %I of argument #%d", (LUAI_UACINT)v->row, v->argno);
}

// A floats(n) vector: n single-precision numbers.
typedef struct {
    lua_Integer n;
    float v[];
} floats_t;

#define FLOATS "sos.la.floats"

typedef struct {
    lua_State *L;
    unsigned count;
} ticker_t;

static void tick(ticker_t *tk) {
    if (++tk->count % TICK_EVERY == 0)
        sos_lua_match_tick(tk->L);
}

static Table *table_at(lua_State *L, int idx) {
    // lua_topointer gives a table's Table *; it is the script's, and these functions change it.
    return (Table *)(uintptr_t)lua_topointer(L, idx);
}

// The floats at idx, or NULL. Every function here holds floats' metatable as upvalue 1: comparing
// with it is much cheaper than luaL_testudata's lookup by name in the registry, which cost about
// 7 us an argument on the board.
static floats_t *to_floats(lua_State *L, int idx) {
    void *p = lua_touserdata(L, idx);
    if (p == NULL || !lua_getmetatable(L, idx))
        return NULL;
    int yes = lua_rawequal(L, -1, lua_upvalueindex(1));
    lua_pop(L, 1);
    return yes ? (floats_t *)p : NULL;
}

// v's elements if it is floats holding at least i1, else NULL: the fast loops' test.
static float *span(const vec_t *v, lua_Integer i1) {
    return (v->f != NULL && i1 <= v->fn) ? v->f : NULL;
}

// A table or a floats vector.
static vec_t vec_arg(lua_State *L, int arg) {
    vec_t v = {NULL, NULL, 0, arg, arg, 0};
    if (lua_type(L, arg) == LUA_TTABLE) {
        v.t = table_at(L, arg);
        return v;
    }
    floats_t *fl = to_floats(L, arg);
    if (fl == NULL) {
        luaL_typeerror(L, arg, "table or floats");
        __builtin_unreachable();        // luaL_typeerror doesn't return
    }
    v.f = fl->v;
    v.fn = fl->n;
    return v;
}

static l_noret floats_range(lua_State *L, const vec_t *v, lua_Integer i) {
    luaL_error(L, "index %I is outside %s (floats of %I)", (LUAI_UACINT)i, vname(L, v),
               (LUAI_UACINT)v->fn);
    __builtin_unreachable();            // luaL_error doesn't return
}

static lua_Number vget_slow(lua_State *L, const vec_t *v, lua_Integer i) {
    if (lua_rawgeti(L, v->arg, i) != LUA_TNUMBER)
        luaL_error(L, "element %I of %s isn't a number", (LUAI_UACINT)i, vname(L, v));
    lua_Number d = lua_tonumber(L, -1);
    lua_pop(L, 1);
    return d;
}

// v[i] as a float (an integer is converted).
static inline lua_Number vget(lua_State *L, const vec_t *v, lua_Integer i) {
    if (v->f != NULL) {
        if (i < 1 || i > v->fn)
            floats_range(L, v, i);
        return (lua_Number)v->f[i - 1];
    }
    Table *t = v->t;
    lua_Unsigned u = (lua_Unsigned)i - 1u;
    if (u < t->asize) {
        lu_byte tag = *getArrTag(t, u);
        if (tag == LUA_VNUMFLT)
            return getArrVal(t, u)->n;
        if (tag == LUA_VNUMINT)
            return (lua_Number)getArrVal(t, u)->i;
    }
    return vget_slow(L, v, i);
}

// v[i] = d. Floats aren't collectable, so writing one needs no GC barrier.
static inline void vset(lua_State *L, const vec_t *v, lua_Integer i, lua_Number d) {
    if (v->f != NULL) {
        if (i < 1 || i > v->fn)
            floats_range(L, v, i);
        v->f[i - 1] = (float)d;
        return;
    }
    Table *t = v->t;
    lua_Unsigned u = (lua_Unsigned)i - 1u;
    if (u < t->asize) {
        *getArrTag(t, u) = LUA_VNUMFLT;
        getArrVal(t, u)->n = d;
        return;
    }
    lua_pushnumber(L, d);
    lua_rawseti(L, v->arg, i);
}

// v[i] in single precision.
static inline float fget(lua_State *L, const vec_t *v, lua_Integer i) {
    if (v->f != NULL) {
        if (i < 1 || i > v->fn)
            floats_range(L, v, i);
        return v->f[i - 1];
    }
    return (float)vget(L, v, i);
}

// v[i] = x, in single precision (a table gets x as a Lua float).
static inline void fset(lua_State *L, const vec_t *v, lua_Integer i, float x) {
    if (v->f != NULL) {
        if (i < 1 || i > v->fn)
            floats_range(L, v, i);
        v->f[i - 1] = x;
        return;
    }
    vset(L, v, i, (lua_Number)x);
}

// v[i] as an integer (a float with an exact integer value is converted).
static lua_Integer vgeti(lua_State *L, const vec_t *v, lua_Integer i) {
    if (v->f != NULL)
        return luaL_error(L, "%s holds floats, not integers", vname(L, v));
    Table *t = v->t;
    lua_Unsigned u = (lua_Unsigned)i - 1u;
    if (u < t->asize && *getArrTag(t, u) == LUA_VNUMINT)
        return getArrVal(t, u)->i;
    lua_rawgeti(L, v->arg, i);
    int ok;
    lua_Integer k = lua_tointegerx(L, -1, &ok);
    if (!ok || lua_type(L, -1) != LUA_TNUMBER)
        luaL_error(L, "element %I of %s isn't an integer", (LUAI_UACINT)i, vname(L, v));
    lua_pop(L, 1);
    return k;
}

static void vseti(lua_State *L, const vec_t *v, lua_Integer i, lua_Integer k) {
    if (v->f != NULL) {
        luaL_error(L, "%s holds floats, not integers", vname(L, v));
        return;
    }
    Table *t = v->t;
    lua_Unsigned u = (lua_Unsigned)i - 1u;
    if (u < t->asize) {
        *getArrTag(t, u) = LUA_VNUMINT;
        getArrVal(t, u)->i = k;
        return;
    }
    lua_pushinteger(L, k);
    lua_rawseti(L, v->arg, i);
}

// --- matrices: lu() and solve() ---------------------------------------------------------------

// Row r's element k (0-based) of a matrix whose rows hold at least n elements in their array part.
static inline lua_Number rget(lua_State *L, Table *t, unsigned k, int row) {
    lu_byte tag = *getArrTag(t, k);
    if (tag == LUA_VNUMFLT)
        return getArrVal(t, k)->n;
    if (tag == LUA_VNUMINT)
        return (lua_Number)getArrVal(t, k)->i;
    luaL_error(L, "row %d, column %d isn't a number", row, (int)k + 1);
    return 0.0;
}

static inline void rset(Table *t, unsigned k, lua_Number d) {
    *getArrTag(t, k) = LUA_VNUMFLT;
    getArrVal(t, k)->n = d;
}

// Rows 1 to n of matrix a (argument 1) into rows[0..n-1], each checked to have n elements in
// its array part.
static void get_rows(lua_State *L, int n, Table **rows) {
    for (int i = 1; i <= n; i++) {
        if (lua_rawgeti(L, 1, i) != LUA_TTABLE)
            luaL_error(L, "row %d isn't a table", i);
        Table *t = table_at(L, -1);
        lua_pop(L, 1);                  // still held by the matrix
        if (t->asize < (unsigned)n)
            luaL_error(L, "row %d isn't an array of %d numbers (make it with table.create)", i, n);
        rows[i - 1] = t;
    }
}

// Whether matrix a's (argument 1) first row is floats.
static int floats_rows(lua_State *L) {
    lua_rawgeti(L, 1, 1);
    int yes = to_floats(L, -1) != NULL;
    lua_pop(L, 1);
    return yes;
}

// Rows 1 to n of a floats matrix (argument 1) into rows[0..n-1], each checked to hold n.
static void get_frows(lua_State *L, int n, float **rows) {
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        floats_t *fl = to_floats(L, -1);
        lua_pop(L, 1);                  // still held by the matrix
        if (fl == NULL) {
            luaL_error(L, "row %d isn't floats, as row 1 is", i);
            __builtin_unreachable();
        }
        if (fl->n < n)
            luaL_error(L, "row %d holds %d floats, fewer than %d", i, (int)fl->n, n);
        rows[i - 1] = fl->v;
    }
}

// Swaps rows i and j (0-based) of matrix a (argument 1), as tables or floats.
static void swap_rows(lua_State *L, int i, int j) {
    lua_rawgeti(L, 1, i + 1);
    lua_rawgeti(L, 1, j + 1);
    lua_rawseti(L, 1, i + 1);           // a[i] = the old a[j]
    lua_rawseti(L, 1, j + 1);           // a[j] = the old a[i]
}

// indx[1..n] = piv[0..n-1]. lu() calls it last.
static void set_indx(lua_State *L, const vec_t *indx, const int *piv, int n) {
    for (int j = 0; j < n; j++)
        vseti(L, indx, j + 1, piv[j]);
}

static int check_n(lua_State *L, int arg) {
    lua_Integer n = luaL_checkinteger(L, arg);
    luaL_argcheck(L, n >= 1 && n <= MAX_N, arg, "n must be from 1 to 100000");
    return (int)n;
}

// lu() on rows of floats, in single precision: l_lu's loops with float for lua_Number.
static int lu_floats(lua_State *L, int n, const vec_t *indx) {
    float **rows = (float **)lua_newuserdatauv(L, (size_t)n * sizeof(float *), 0);
    float *vv = (float *)lua_newuserdatauv(L, (size_t)n * sizeof(float), 0);
    int *piv = (int *)lua_newuserdatauv(L, (size_t)n * sizeof(int), 0);
    get_frows(L, n, rows);

    for (int i = 0; i < n; i++) {
        sos_lua_match_tick(L);
        float big = 0.0f;
        for (int j = 0; j < n; j++) {
            float v = fabsf(rows[i][j]);
            if (v > big)
                big = v;
        }
        if (big == 0.0f) {
            lua_pushnil(L);
            lua_pushfstring(L, "singular matrix (row %d)", i + 1);
            return 2;
        }
        vv[i] = 1.0f / big;
    }
    for (int j = 0; j < n; j++) {
        sos_lua_match_tick(L);
        int imax = j;
        float big = 0.0f;
        for (int i = j; i < n; i++) {
            float dum = vv[i] * fabsf(rows[i][j]);
            if (dum >= big) {
                imax = i;
                big = dum;
            }
        }
        if (imax != j) {
            swap_rows(L, imax, j);
            float *t = rows[imax];
            rows[imax] = rows[j];
            rows[j] = t;
            vv[imax] = vv[j];
        }
        piv[j] = imax + 1;
        float *rj = rows[j];
        if (rj[j] == 0.0f) {
            set_indx(L, indx, piv, j + 1);
            lua_pushnil(L);
            lua_pushfstring(L, "singular matrix (column %d)", j + 1);
            return 2;
        }
        if (j == n - 1)
            break;
        float dum = 1.0f / rj[j];
        for (int i = j + 1; i < n; i++) {
            sos_lua_match_tick(L);
            float *ri = rows[i];
            float f = ri[j] * dum;
            ri[j] = f;
            if (f != 0.0f) {
                for (int k = j + 1; k < n; k++)
                    ri[k] = ri[k] - f * rj[k];
            }
        }
    }
    set_indx(L, indx, piv, n);
    lua_pushvalue(L, 3);
    return 1;
}

// solve() with rows of floats, in single precision; b keeps whatever it is.
static int solve_floats(lua_State *L, int n, const vec_t *indx, const vec_t *b) {
    float **rows = (float **)lua_newuserdatauv(L, (size_t)n * sizeof(float *), 0);
    get_frows(L, n, rows);
    int ii = 0;
    for (int i = 1; i <= n; i++) {
        sos_lua_match_tick(L);
        lua_Integer ll = vgeti(L, indx, i);
        if (ll < 1 || ll > n)
            return luaL_error(L, "indx[%d] isn't a row from 1 to %d", i, n);
        float sum = fget(L, b, ll);
        vset(L, b, ll, (lua_Number)fget(L, b, i));
        if (ii != 0) {
            const float *ri = rows[i - 1];
            for (int j = ii; j <= i - 1; j++)
                sum = sum - ri[j - 1] * fget(L, b, j);
        } else if (sum != 0.0f) {
            ii = i;
        }
        vset(L, b, i, (lua_Number)sum);
    }
    for (int i = n; i >= 1; i--) {
        sos_lua_match_tick(L);
        const float *ri = rows[i - 1];
        float sum = fget(L, b, i);
        for (int j = i + 1; j <= n; j++)
            sum = sum - ri[j - 1] * fget(L, b, j);
        vset(L, b, i, (lua_Number)(sum / ri[i - 1]));
    }
    return 0;
}

// sos.la.lu(a, n [, indx]): factors the n by n matrix a in place, with partial pivoting on
// implicitly scaled rows, a later row winning a tie (XFOIL's LUDCMP, Numerical Recipes'
// ludcmp). Rows are swapped as tables, not copied. indx[j] is the row swapped with row j at step
// j; it is written at the end, up to the step reached, so after an error or a stop it doesn't
// describe the rows, which may be swapped already. Returns indx (a new table if none is given), or
// nil and why for a singular matrix. The Lua:
//
//   for i = 1, n: vv[i] = 1 / max_j |a[i][j]|
//   for j = 1, n:
//     imax = the last i >= j with the largest vv[i] * |a[i][j]|; swap rows imax and j
//     for i = j+1, n: f = a[i][j] * (1 / a[j][j]); a[i][j] = f
//       if f ~= 0: for k = j+1, n: a[i][k] = a[i][k] - f * a[j][k]
static int l_lu(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int n = check_n(L, 2);
    if (lua_isnoneornil(L, 3)) {
        lua_settop(L, 2);
        lua_createtable(L, n, 0);
    } else {
        luaL_checktype(L, 3, LUA_TTABLE);
        lua_settop(L, 3);
    }
    vec_t indx = vec_arg(L, 3);
    if (floats_rows(L))
        return lu_floats(L, n, &indx);
    Table **rows = (Table **)lua_newuserdatauv(L, (size_t)n * sizeof(Table *), 0);
    lua_Number *vv = (lua_Number *)lua_newuserdatauv(L, (size_t)n * sizeof(lua_Number), 0);
    int *piv = (int *)lua_newuserdatauv(L, (size_t)n * sizeof(int), 0);
    get_rows(L, n, rows);

    for (int i = 0; i < n; i++) {
        sos_lua_match_tick(L);
        lua_Number big = 0.0;
        for (int j = 0; j < n; j++) {
            lua_Number v = l_mathop(fabs)(rget(L, rows[i], (unsigned)j, i + 1));
            if (v > big)
                big = v;
        }
        if (big == 0.0) {
            lua_pushnil(L);
            lua_pushfstring(L, "singular matrix (row %d)", i + 1);
            return 2;
        }
        vv[i] = 1.0 / big;
    }
    for (int j = 0; j < n; j++) {
        sos_lua_match_tick(L);
        int imax = j;
        lua_Number big = 0.0;
        for (int i = j; i < n; i++) {
            lua_Number dum = vv[i] * l_mathop(fabs)(rget(L, rows[i], (unsigned)j, i + 1));
            if (dum >= big) {
                imax = i;
                big = dum;
            }
        }
        if (imax != j) {
            swap_rows(L, imax, j);
            Table *t = rows[imax];
            rows[imax] = rows[j];
            rows[j] = t;
            vv[imax] = vv[j];
        }
        piv[j] = imax + 1;
        Table *rj = rows[j];
        lua_Number pivot = rget(L, rj, (unsigned)j, j + 1);
        if (pivot == 0.0) {
            set_indx(L, &indx, piv, j + 1);
            lua_pushnil(L);
            lua_pushfstring(L, "singular matrix (column %d)", j + 1);
            return 2;
        }
        if (j == n - 1)
            break;
        lua_Number dum = 1.0 / pivot;
        for (int i = j + 1; i < n; i++) {
            sos_lua_match_tick(L);
            Table *ri = rows[i];
            lua_Number f = rget(L, ri, (unsigned)j, i + 1) * dum;
            rset(ri, (unsigned)j, f);
            if (f != 0.0) {
                for (int k = j + 1; k < n; k++) {
                    lua_Number rik = rget(L, ri, (unsigned)k, i + 1);
                    rset(ri, (unsigned)k, rik - f * rget(L, rj, (unsigned)k, j + 1));
                }
            }
        }
    }
    set_indx(L, &indx, piv, n);
    lua_pushvalue(L, 3);
    return 1;
}

// sos.la.solve(a, n, indx, b): solves with lu()'s factors; b (length n) is replaced by the
// solution. Nothing is returned. The Lua (BAKSUB):
//
//   ii = 0
//   for i = 1, n: ll = indx[i]; sum = b[ll]; b[ll] = b[i]
//     if ii ~= 0: for j = ii, i-1: sum = sum - a[i][j] * b[j]
//     elseif sum ~= 0: ii = i
//     b[i] = sum
//   for i = n, 1, -1: sum = b[i]; for j = i+1, n: sum = sum - a[i][j] * b[j]; b[i] = sum / a[i][i]
static int l_solve(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int n = check_n(L, 2);
    vec_t indx = vec_arg(L, 3);
    vec_t b = vec_arg(L, 4);
    lua_settop(L, 4);
    if (floats_rows(L))
        return solve_floats(L, n, &indx, &b);
    Table **rows = (Table **)lua_newuserdatauv(L, (size_t)n * sizeof(Table *), 0);
    get_rows(L, n, rows);

    int ii = 0;
    for (int i = 1; i <= n; i++) {
        sos_lua_match_tick(L);
        lua_Integer ll = vgeti(L, &indx, i);
        if (ll < 1 || ll > n)
            return luaL_error(L, "indx[%d] isn't a row from 1 to %d", i, n);
        lua_Number sum = vget(L, &b, ll);
        vset(L, &b, ll, vget(L, &b, i));
        if (ii != 0) {
            Table *ri = rows[i - 1];
            for (int j = ii; j <= i - 1; j++)
                sum = sum - rget(L, ri, (unsigned)(j - 1), i) * vget(L, &b, j);
        } else if (sum != 0.0) {
            ii = i;
        }
        vset(L, &b, i, sum);
    }
    for (int i = n; i >= 1; i--) {
        sos_lua_match_tick(L);
        Table *ri = rows[i - 1];
        lua_Number sum = vget(L, &b, i);
        for (int j = i + 1; j <= n; j++)
            sum = sum - rget(L, ri, (unsigned)(j - 1), i) * vget(L, &b, j);
        vset(L, &b, i, sum / rget(L, ri, (unsigned)(i - 1), i));
    }
    return 0;
}

// --- vectors ------------------------------------------------------------------------------------

#define MAX_TERMS 8

// The range i0..i1 from arguments arg and arg+1: i0 from 1; i1 below i0 is an empty range.
static void range_args(lua_State *L, int arg, lua_Integer *i0, lua_Integer *i1) {
    *i0 = luaL_checkinteger(L, arg);
    *i1 = luaL_checkinteger(L, arg + 1);
    luaL_argcheck(L, *i0 >= 1, arg, "the range starts at 1 or later");
}

// The number of indices from i0 to i1 (0 when i1 < i0): loops count with it, so i1 may be
// math.maxinteger without the index overflowing. range_args checked i0 >= 1.
static lua_Unsigned range_len(lua_Integer i0, lua_Integer i1) {
    return i1 < i0 ? 0u : (lua_Unsigned)(i1 - i0) + 1u;
}

// (coefficient, vector) pairs from argument `arg` on: how many (1 to max).
static int term_args(lua_State *L, int arg, int max, lua_Number *c, vec_t *v) {
    int top = lua_gettop(L);
    int pairs = (top - arg + 1) / 2;
    luaL_argcheck(L, pairs >= 1 && pairs <= max && (top - arg + 1) % 2 == 0, arg,
                  "expected pairs of a number and a vector");
    for (int k = 0; k < pairs; k++) {
        c[k] = luaL_checknumber(L, arg + 2 * k);
        v[k] = vec_arg(L, arg + 2 * k + 1);
    }
    for (int k = pairs; k < max; k++) {     // unused: a real table all the same
        c[k] = 0.0;
        v[k] = v[0];
    }
    return pairs;
}

// sos.la.sub(r, i0, i1, t1, m1 [, t2, m2 [, t3, m3]]): for l = i0, i1:
//   r[l] = r[l] - t1 * m1[l]                                   (one pair)
//   r[l] = r[l] - (t1 * m1[l] + t2 * m2[l] [+ t3 * m3[l]])     (two or three)
// r may be one of the m.
static int l_sub(lua_State *L) {
    vec_t r = vec_arg(L, 1);
    lua_Integer i0, i1;
    range_args(L, 2, &i0, &i1);
    lua_Number t[3];
    vec_t m[3];
    int pairs = term_args(L, 4, 3, t, m);
    ticker_t tk = {L, 0};
    if (r.f != NULL) {
        float ft[3] = {(float)t[0], (float)t[1], (float)t[2]};
        float *rp = span(&r, i1), *p0 = span(&m[0], i1), *p1 = span(&m[1], i1);
        float *p2 = span(&m[2], i1);
        if (i0 >= 1 && i0 <= i1 && rp && p0 && p1 && p2) {   // (range_args checked i0)
            // all floats, the range in all: plain loops (0-based), a stop check per chunk
            for (int lo = (int)i0 - 1, end = (int)i1; lo < end; lo += (int)TICK_EVERY) {
                int hi = end - lo > (int)TICK_EVERY ? lo + (int)TICK_EVERY : end;
                if (pairs == 1) {
                    for (int l = lo; l < hi; l++)
                        rp[l] = rp[l] - ft[0] * p0[l];
                } else if (pairs == 2) {
                    for (int l = lo; l < hi; l++)
                        rp[l] = rp[l] - (ft[0] * p0[l] + ft[1] * p1[l]);
                } else {
                    for (int l = lo; l < hi; l++)
                        rp[l] = rp[l] - (ft[0] * p0[l] + ft[1] * p1[l] + ft[2] * p2[l]);
                }
                if (hi - lo == (int)TICK_EVERY)
                    sos_lua_match_tick(L);
            }
            return 0;
        }
        for (lua_Unsigned u = 0, len = range_len(i0, i1); u < len; u++) {
            lua_Integer l = i0 + (lua_Integer)u;
            float rl = fget(L, &r, l);
            float fs = ft[0] * fget(L, &m[0], l);
            if (pairs > 1) {
                fs = fs + ft[1] * fget(L, &m[1], l);
                if (pairs > 2)
                    fs = fs + ft[2] * fget(L, &m[2], l);
            }
            fset(L, &r, l, rl - fs);
            tick(&tk);
        }
        return 0;
    }
    for (lua_Unsigned u = 0, len = range_len(i0, i1); u < len; u++) {
        lua_Integer l = i0 + (lua_Integer)u;
        lua_Number rl = vget(L, &r, l);
        lua_Number s = t[0] * vget(L, &m[0], l);
        if (pairs > 1) {
            s = s + t[1] * vget(L, &m[1], l);
            if (pairs > 2)
                s = s + t[2] * vget(L, &m[2], l);
        }
        vset(L, &r, l, rl - s);
        tick(&tk);
    }
    return 0;
}

// sos.la.comb(d, i0, i1, c1, v1 [, c2, v2 ...]) (up to 8 pairs): for l = i0, i1:
//   d[l] = c1 * v1[l] + c2 * v2[l] + ...       (added from the left)
// d may be one of the v: comb(v, i0, i1, s, v) scales v in place.
static int l_comb(lua_State *L) {
    vec_t d = vec_arg(L, 1);
    lua_Integer i0, i1;
    range_args(L, 2, &i0, &i1);
    lua_Number c[MAX_TERMS];
    vec_t v[MAX_TERMS];
    int pairs = term_args(L, 4, MAX_TERMS, c, v);
    ticker_t tk = {L, 0};
    if (d.f != NULL) {
        float fc[MAX_TERMS];
        float *dp = span(&d, i1), *vp[MAX_TERMS];
        int all = i0 >= 1 && i0 <= i1 && dp != NULL;
        for (int k = 0; k < MAX_TERMS; k++) {
            fc[k] = (float)c[k];
            vp[k] = span(&v[k], i1);
            all = all && vp[k] != NULL;
        }
        if (all) {
            for (int lo = (int)i0 - 1, end = (int)i1; lo < end; lo += (int)TICK_EVERY) {
                int hi = end - lo > (int)TICK_EVERY ? lo + (int)TICK_EVERY : end;
                for (int l = lo; l < hi; l++) {
                    float fs = fc[0] * vp[0][l];
                    for (int k = 1; k < pairs; k++)
                        fs = fs + fc[k] * vp[k][l];
                    dp[l] = fs;
                }
                if (hi - lo == (int)TICK_EVERY)
                    sos_lua_match_tick(L);
            }
            return 0;
        }
        for (lua_Unsigned u = 0, len = range_len(i0, i1); u < len; u++) {
            lua_Integer l = i0 + (lua_Integer)u;
            float fs = fc[0] * fget(L, &v[0], l);
            for (int k = 1; k < pairs; k++)
                fs = fs + fc[k] * fget(L, &v[k], l);
            fset(L, &d, l, fs);
            tick(&tk);
        }
        return 0;
    }
    for (lua_Unsigned u = 0, len = range_len(i0, i1); u < len; u++) {
        lua_Integer l = i0 + (lua_Integer)u;
        lua_Number s = c[0] * vget(L, &v[0], l);
        for (int k = 1; k < pairs; k++)
            s = s + c[k] * vget(L, &v[k], l);
        vset(L, &d, l, s);
        tick(&tk);
    }
    return 0;
}

// sos.la.gather(d, c, w, src, idx, n): for j = 1, n: d[j] = c * w[j] * src[idx[j]]
// (that is (c * w[j]) * src[idx[j]]). idx holds integers.
static int l_gather(lua_State *L) {
    vec_t d = vec_arg(L, 1);
    lua_Number c = luaL_checknumber(L, 2);
    vec_t w = vec_arg(L, 3);
    vec_t src = vec_arg(L, 4);
    vec_t idx = vec_arg(L, 5);
    lua_Integer n = luaL_checkinteger(L, 6);
    ticker_t tk = {L, 0};
    if (d.f != NULL) {
        float fc = (float)c;
        for (lua_Integer j = 1; j <= n; j++) {
            float x = fget(L, &src, vgeti(L, &idx, j));
            fset(L, &d, j, fc * fget(L, &w, j) * x);
            tick(&tk);
        }
        return 0;
    }
    for (lua_Integer j = 1; j <= n; j++) {
        lua_Number x = vget(L, &src, vgeti(L, &idx, j));
        vset(L, &d, j, c * vget(L, &w, j) * x);
        tick(&tk);
    }
    return 0;
}

// sos.la.gdot(c, w, src, idx, n, x1 [, x2]): the sum over j = 1, n of c * w[j] * src[idx[j]] *
// x1[j], added from 0 in order of j (that is s = s + ((c * w[j]) * src[idx[j]]) * x1[j]); and
// the same with x2. Returns one or two sums.
static int l_gdot(lua_State *L) {
    lua_Number c = luaL_checknumber(L, 1);
    vec_t w = vec_arg(L, 2);
    vec_t src = vec_arg(L, 3);
    vec_t idx = vec_arg(L, 4);
    lua_Integer n = luaL_checkinteger(L, 5);
    vec_t x1 = vec_arg(L, 6);
    int two = !lua_isnoneornil(L, 7);
    vec_t x2 = two ? vec_arg(L, 7) : x1;
    lua_Number s1 = 0.0, s2 = 0.0;
    ticker_t tk = {L, 0};
    if (src.f != NULL) {
        float fc = (float)c, f1 = 0.0f, f2 = 0.0f;
        for (lua_Integer j = 1; j <= n; j++) {
            float e = fc * fget(L, &w, j) * fget(L, &src, vgeti(L, &idx, j));
            f1 = f1 + e * fget(L, &x1, j);
            if (two)
                f2 = f2 + e * fget(L, &x2, j);
            tick(&tk);
        }
        s1 = (lua_Number)f1;
        s2 = (lua_Number)f2;
    } else {
        for (lua_Integer j = 1; j <= n; j++) {
            lua_Number e = c * vget(L, &w, j) * vget(L, &src, vgeti(L, &idx, j));
            s1 = s1 + e * vget(L, &x1, j);
            if (two)
                s2 = s2 + e * vget(L, &x2, j);
            tick(&tk);
        }
    }
    lua_pushnumber(L, s1);
    if (!two)
        return 1;
    lua_pushnumber(L, s2);
    return 2;
}

// --- columns ------------------------------------------------------------------------------------

static vec_t row_at(lua_State *L, int arg, lua_Integer k);

// sos.la.mv(d, a, x, i0, i1, n [, d2, x2 ...]) (up to 8 pairs of d and x): for i = i0, i1:
//   d[i] = the sum over j = 1, n of a[i][j] * x[j], added from 0 in order of j
// (s = s + a[i][j] * x[j]), and the same for each further pair, row i being read once for all of
// them. A pair is computed in single precision when its d is floats. No d may be one of the x
// (refused). A d that is a row of a is not refused: its elements change as they are computed.
static int l_mv(lua_State *L) {
    int top = lua_gettop(L);
    luaL_argcheck(L, top >= 6 && (top - 6) % 2 == 0 && (top - 6) / 2 + 1 <= MAX_TERMS, top,
                  "expected d, a, x, i0, i1, n and up to 7 more pairs of d and x");
    luaL_checktype(L, 2, LUA_TTABLE);
    lua_Integer i0, i1;
    range_args(L, 4, &i0, &i1);
    lua_Integer n = luaL_checkinteger(L, 6);
    luaL_argcheck(L, n >= 0 && n <= MAX_N, 6, "n must be from 0 to 100000");
    int pairs = (top - 6) / 2 + 1;
    vec_t d[MAX_TERMS], x[MAX_TERMS];
    float *xp[MAX_TERMS];
    for (int k = 0; k < pairs; k++) {
        int darg = k == 0 ? 1 : 7 + 2 * (k - 1);
        int xarg = k == 0 ? 3 : 8 + 2 * (k - 1);
        d[k] = vec_arg(L, darg);
        x[k] = vec_arg(L, xarg);
        xp[k] = span(&x[k], n);
    }
    for (int k = 0; k < pairs; k++) {
        int darg = k == 0 ? 1 : 7 + 2 * (k - 1);
        for (int m = 0; m < pairs; m++)
            luaL_argcheck(L, !lua_rawequal(L, darg, m == 0 ? 3 : 8 + 2 * (m - 1)), darg,
                          "a d can't be one of the x");
    }
    ticker_t tk = {L, 0};
    for (lua_Unsigned c = 0, len = range_len(i0, i1); c < len; c++) {
        lua_Integer i = i0 + (lua_Integer)c;
        sos_lua_match_tick(L);
        vec_t r = row_at(L, 2, i);
        float *rp = span(&r, n);
        for (int k = 0; k < pairs; k++) {
            if (d[k].f != NULL) {
                float s = 0.0f;
                if (rp != NULL && xp[k] != NULL) {      // plain arrays
                    const float *xk = xp[k];
                    for (lua_Integer j = 0; j < n; j++)
                        s = s + rp[j] * xk[j];
                } else {
                    for (lua_Integer j = 1; j <= n; j++) {
                        s = s + fget(L, &r, j) * fget(L, &x[k], j);
                        tick(&tk);
                    }
                }
                fset(L, &d[k], i, s);
            } else {
                lua_Number s = 0.0;
                for (lua_Integer j = 1; j <= n; j++) {
                    s = s + vget(L, &r, j) * vget(L, &x[k], j);
                    tick(&tk);
                }
                vset(L, &d[k], i, s);
            }
        }
        lua_pop(L, 1);
    }
    return 0;
}

// Row k of the matrix at argument `arg`, pushed on the stack, as a vector.
static vec_t row_at(lua_State *L, int arg, lua_Integer k) {
    lua_rawgeti(L, arg, k);
    int top = lua_gettop(L);
    vec_t v = {NULL, NULL, 0, top, arg, k};
    if (lua_type(L, top) == LUA_TTABLE) {
        v.t = table_at(L, top);
        return v;
    }
    floats_t *fl = to_floats(L, top);
    if (fl == NULL) {
        luaL_error(L, "row %I of argument #%d isn't a table or floats", (LUAI_UACINT)k, arg);
        __builtin_unreachable();
    }
    v.f = fl->v;
    v.fn = fl->n;
    return v;
}

// sos.la.getcol(d, a, j, i0, i1): for k = i0, i1: d[k] = a[k][j]. One call instead of a Lua
// loop, where reading floats costs a metamethod each.
static int l_getcol(lua_State *L) {
    vec_t d = vec_arg(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    lua_Integer j = luaL_checkinteger(L, 3);
    lua_Integer i0, i1;
    range_args(L, 4, &i0, &i1);
    ticker_t tk = {L, 0};
    for (lua_Unsigned c = 0, len = range_len(i0, i1); c < len; c++) {
        lua_Integer k = i0 + (lua_Integer)c;
        vec_t r = row_at(L, 2, k);
        lua_Number x = vget(L, &r, j);
        lua_pop(L, 1);
        vset(L, &d, k, x);
        tick(&tk);
    }
    return 0;
}

// sos.la.setcol(a, j, s, i0, i1): for k = i0, i1: a[k][j] = s[k].
static int l_setcol(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_Integer j = luaL_checkinteger(L, 2);
    vec_t src = vec_arg(L, 3);
    lua_Integer i0, i1;
    range_args(L, 4, &i0, &i1);
    ticker_t tk = {L, 0};
    for (lua_Unsigned c = 0, len = range_len(i0, i1); c < len; c++) {
        lua_Integer k = i0 + (lua_Integer)c;
        lua_Number x = vget(L, &src, k);
        vec_t r = row_at(L, 1, k);
        vset(L, &r, j, x);
        lua_pop(L, 1);
        tick(&tk);
    }
    return 0;
}

// --- floats(n) ----------------------------------------------------------------------------------

#define MAX_FLOATS (16 * 1024 * 1024)

// sos.la.floats(n): n single-precision numbers, all 0, indexed from 1 like a table: v[i] reads
// one (a Lua float; nil outside 1..n), v[i] = x rounds x to single precision (an error outside
// 1..n: the size is fixed), #v is n.
static int l_floats(lua_State *L) {
    lua_Integer n = luaL_checkinteger(L, 1);
    luaL_argcheck(L, n >= 0 && n <= MAX_FLOATS, 1, "n must be from 0 to 16777216");
    floats_t *fl =
        (floats_t *)lua_newuserdatauv(L, sizeof(floats_t) + (size_t)n * sizeof(float), 0);
    fl->n = n;
    for (lua_Integer i = 0; i < n; i++)
        fl->v[i] = 0.0f;
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_setmetatable(L, -2);
    return 1;
}

static int floats_index(lua_State *L) {
    floats_t *fl = to_floats(L, 1);
    if (fl == NULL)
        return luaL_typeerror(L, 1, "floats");
    int ok = 0;
    lua_Integer i = lua_type(L, 2) == LUA_TNUMBER ? lua_tointegerx(L, 2, &ok) : 0;
    if (ok && (lua_Unsigned)i - 1u < (lua_Unsigned)fl->n)
        lua_pushnumber(L, (lua_Number)fl->v[i - 1]);
    else
        lua_pushnil(L);
    return 1;
}

static int floats_newindex(lua_State *L) {
    floats_t *fl = to_floats(L, 1);
    if (fl == NULL)
        return luaL_typeerror(L, 1, "floats");
    int ok = 0;
    lua_Integer i = lua_type(L, 2) == LUA_TNUMBER ? lua_tointegerx(L, 2, &ok) : 0;
    if (!ok || (lua_Unsigned)i - 1u >= (lua_Unsigned)fl->n)
        return luaL_error(L, "index outside floats of %I", (LUAI_UACINT)fl->n);
    fl->v[i - 1] = (float)luaL_checknumber(L, 3);
    return 0;
}

static int floats_len(lua_State *L) {
    floats_t *fl = to_floats(L, 1);
    if (fl == NULL)
        return luaL_typeerror(L, 1, "floats");
    lua_pushinteger(L, fl->n);
    return 1;
}

static const luaL_Reg floats_meta[] = {
    {"__index", floats_index},
    {"__newindex", floats_newindex},
    {"__len", floats_len},
    {NULL, NULL},
};

static const luaL_Reg la_lib[] = {
    {"lu", l_lu},         {"solve", l_solve},   {"sub", l_sub},
    {"comb", l_comb},     {"gather", l_gather}, {"gdot", l_gdot},
    {"mv", l_mv},         {"getcol", l_getcol}, {"setcol", l_setcol},
    {"floats", l_floats},
    {NULL, NULL},
};

// The library; floats' metatable is upvalue 1 of every function and metamethod (to_floats).
void lua_la_push(lua_State *L) {
    luaL_newmetatable(L, FLOATS);
    lua_pushvalue(L, -1);
    luaL_setfuncs(L, floats_meta, 1);
    luaL_newlibtable(L, la_lib);
    lua_pushvalue(L, -2);
    luaL_setfuncs(L, la_lib, 1);
    lua_remove(L, -2);
}
