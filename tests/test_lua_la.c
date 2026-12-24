// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for sos.la (src/lua/lua_la.c): each function gives the same bits as the Lua it
// documents, on tables made every way a script makes them (table.create, filled in order, filled
// out of order so elements sit in the hash part, integers among the floats); bad arguments are
// refused with a message; a long factorization stops when the script is stopped. With a floats
// vector as the destination, the bits of the same Lua with every operation rounded to single
// precision (f32 below: a double operation on singles, rounded to single, is the single one).

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_la.h"
#include "test.h"

static unsigned ticks;
static unsigned stop_after;             // 0: never stop

// lua_core1.c's stop check, as the test sees it: count, and stop when told.
void sos_lua_match_tick(lua_State *L);
void sos_lua_match_tick(lua_State *L) {
    ticks++;
    if (stop_after && ticks >= stop_after)
        luaL_error(L, "interrupted");
}

static lua_State *L;

// The state's allocator, with a full collection at the at-th growth from here on (0: none).
static unsigned collect_at;

static void *alloc(void *ud, void *p, size_t osize, size_t nsize) {
    (void)ud;
    if (nsize == 0) {
        free(p);
        return NULL;
    }
    if ((p == NULL || nsize > osize) && collect_at && --collect_at == 0)
        return NULL;                    // Lua collects, then asks again
    return realloc(p, nsize);
}

// Run `code`; its first result (or error) as text into out. True if it ran without error.
static bool run(const char *code, char *out, size_t cap) {
    int r = luaL_dostring(L, code);
    const char *s = lua_tostring(L, -1);
    snprintf(out, cap, "%s", s ? s : (lua_isnil(L, -1) ? "nil" : (lua_isboolean(L, -1) ?
             (lua_toboolean(L, -1) ? "true" : "false") : "?")));
    lua_settop(L, 0);
    return r == LUA_OK;
}

// Run `code`, which must return true; otherwise print what it returned or raised.
static bool run_ok(const char *code) {
    char out[512];
    bool ok = run(code, out, sizeof(out));
    if (!ok || strcmp(out, "true")) {
        printf("    %s\n", out);
        return false;
    }
    return true;
}

#define RUN_OK(code) CHECK(run_ok(code))

// Lua versions of each function (sos-apps foil/la.lua's), and table makers, as globals.
static const char *const PRELUDE =
    "function same_number(x) return x end\n"
    "function f32(x) return (string.unpack('f', string.pack('f', x))) end\n"
    // R rounds each operation's result: same_number for the doubles, f32 for single precision.
    "function ref_lu(a, n, indx, R)\n"
    "  R = R or same_number\n"
    "  indx = indx or {}\n"
    "  local vv = {}\n"
    "  for i = 1, n do\n"
    "    local r, big = a[i], 0.0\n"
    "    for j = 1, n do local v = math.abs(r[j]) if v > big then big = v end end\n"
    "    if big == 0.0 then return nil, 'singular matrix (row ' .. i .. ')' end\n"
    "    vv[i] = R(1.0 / big)\n"
    "  end\n"
    "  for j = 1, n do\n"
    "    local imax, big = j, 0.0\n"
    "    for i = j, n do\n"
    "      local dum = R(vv[i] * math.abs(a[i][j]))\n"
    "      if dum >= big then imax, big = i, dum end\n"
    "    end\n"
    "    if imax ~= j then a[imax], a[j] = a[j], a[imax]; vv[imax] = vv[j] end\n"
    "    indx[j] = imax\n"
    "    local rj = a[j]\n"
    "    if rj[j] == 0.0 then return nil, 'singular matrix (column ' .. j .. ')' end\n"
    "    if j ~= n then\n"
    "      local dum = R(1.0 / rj[j])\n"
    "      for i = j + 1, n do\n"
    "        local ri = a[i]\n"
    "        local f = R(ri[j] * dum)\n"
    "        ri[j] = f\n"
    "        if f ~= 0.0 then for k = j + 1, n do ri[k] = R(ri[k] - R(f * rj[k])) end end\n"
    "      end\n"
    "    end\n"
    "  end\n"
    "  return indx\n"
    "end\n"
    "function ref_solve(a, n, indx, b, R)\n"
    "  R = R or same_number\n"
    "  local ii = 0\n"
    "  for i = 1, n do\n"
    "    local ll = indx[i]\n"
    "    local sum = R(b[ll])\n"
    "    b[ll] = R(b[i])\n"
    "    if ii ~= 0 then for j = ii, i - 1 do sum = R(sum - R(a[i][j] * R(b[j]))) end\n"
    "    elseif sum ~= 0.0 then ii = i end\n"
    "    b[i] = sum\n"
    "  end\n"
    "  for i = n, 1, -1 do\n"
    "    local sum = R(b[i])\n"
    "    for j = i + 1, n do sum = R(sum - R(a[i][j] * R(b[j]))) end\n"
    "    b[i] = R(sum / a[i][i])\n"
    "  end\n"
    "end\n"
    // A floats vector holding t's first n values.
    "function floats_of(t, n)\n"
    "  local v = sos.la.floats(n)\n"
    "  for i = 1, n do v[i] = t[i] end\n"
    "  return v\n"
    "end\n"
    // A vector of n values from f(i), made four ways: 'create' (table.create, all in the array
    // part), 'append' (filled 1..n into {}), 'reverse' (filled n..1), 'hash' (a constructor with
    // explicit keys: all in the hash part, so the C API's slower path).
    "function make(n, how, f)\n"
    "  if how == 'hash' then\n"
    "    local parts = {}\n"
    "    for i = 1, n do\n"
    "      local v = f(i)\n"
    "      parts[i] = ('[%d]=%s'):format(i, math.type(v) == 'float' and ('%a'):format(v) or tostring(v))\n"
    "    end\n"
    "    return load('return {' .. table.concat(parts, ',') .. '}')()\n"
    "  end\n"
    "  local t = how == 'create' and table.create(n) or {}\n"
    "  if how == 'reverse' then for i = n, 1, -1 do t[i] = f(i) end\n"
    "  else for i = 1, n do t[i] = f(i) end end\n"
    "  return t\n"
    "end\n"
    "math.randomseed(42)\n"
    "function rnd() return math.random() * 2 - 1 end\n"
    "function copy(t, n, how) return make(n, how or 'create', function(i) return t[i] end) end\n"
    "function same(a, b, n)\n"
    "  for i = 1, n do\n"
    "    if a[i] ~= b[i] or math.type(a[i]) ~= math.type(b[i]) then\n"
    "      error(('element %d: %s against %s'):format(i, tostring(a[i]), tostring(b[i])), 2)\n"
    "    end\n"
    "  end\n"
    "  return true\n"
    "end\n"
    "function matrix(n, f) return make(n, 'create', function(i)\n"
    "  return make(n, 'create', function(j) return f(i, j) end) end) end\n";

TEST(lu_and_solve_give_the_lua_bits) {
    // A random 40 by 40 matrix, with a few equal entries in the first column so ties pick the
    // later row, factored and solved both ways: the same factors, the same pivots, the same x.
    RUN_OK("local n = 40\n"
           "local a = matrix(n, function(i, j) return (j == 1 and i % 7 == 0) and 0.5 or rnd() end)\n"
           "local b = make(n, 'create', function() return rnd() end)\n"
           "local a2 = matrix(n, function(i, j) return a[i][j] end)\n"
           "local b2 = copy(b, n)\n"
           "local p1 = assert(ref_lu(a, n))\n"
           "local p2 = assert(sos.la.lu(a2, n))\n"
           "same(p1, p2, n)\n"
           "for i = 1, n do same(a[i], a2[i], n) end\n"
           "ref_solve(a, n, p1, b)\n"
           "sos.la.solve(a2, n, p2, b2)\n"
           "return same(b, b2, n)");
}

TEST(lu_fills_the_indx_given_and_reads_integers) {
    // Integer elements (as a script writes 0 or 1) read as their value; results are floats.
    RUN_OK("local n = 6\n"
           "local a = matrix(n, function(i, j) return i == j and 7 or (i * j) % 3 end)\n"
           "local a2 = matrix(n, function(i, j) return a[i][j] end)\n"
           "local p = {}\n"
           "local r = sos.la.lu(a2, n, p)\n"
           "assert(r == p, 'returns the indx given')\n"
           "local p1 = assert(ref_lu(a, n))\n"
           "same(p1, p, n)\n"
           "assert(math.type(p[1]) == 'integer')\n"
           "for i = 1, n do for j = 1, n do\n"
           "  local x, y = a[i][j], a2[i][j]\n"
           "  assert(x == y, ('a[%d][%d]: %s against %s'):format(i, j, x, y))\n"
           "  assert(math.type(y) == 'float' or y == x)\n"
           "end end\n"
           "return true");
}

TEST(a_singular_matrix_is_reported_as_the_lua_does) {
    char out[256];
    CHECK(run("local a = matrix(3, function(i, j) return i == 2 and 0 or i + j end)\n"
              "local r, why = sos.la.lu(a, 3) return tostring(r) .. ' ' .. why", out, sizeof(out)));
    CHECK(!strcmp(out, "nil singular matrix (row 2)"));
    CHECK(run("local a = matrix(2, function(i, j) return 1 end)\n"
              "local r, why = sos.la.lu(a, 2) return tostring(r) .. ' ' .. why", out, sizeof(out)));
    CHECK(!strcmp(out, "nil singular matrix (column 2)"));
}

TEST(lu_needs_rows_in_the_array_part) {
    char out[256];
    CHECK(!run("local a = {make(2, 'create', function() return 1.0 end), make(2, 'hash', "
               "function(i) return i end)} return sos.la.lu(a, 2)", out, sizeof(out)));
    CHECK(strstr(out, "row 2 isn't an array of 2 numbers") != NULL);
    CHECK(!run("return sos.la.lu({{1, 'x'}, {0, 1}}, 2)", out, sizeof(out)));
    CHECK(strstr(out, "row 1, column 2 isn't a number") != NULL);
    CHECK(!run("return sos.la.lu({{1}}, 0)", out, sizeof(out)));
    CHECK(strstr(out, "n must be from 1") != NULL);
    CHECK(!run("local a = {{2, 0}, {0, 2}} local p = sos.la.lu(a, 2) p[1] = 5 "
               "sos.la.solve(a, 2, p, {1, 1})", out, sizeof(out)));
    CHECK(strstr(out, "indx[1] isn't a row from 1 to 2") != NULL);
}

TEST(sub_gives_the_lua_bits_with_one_two_and_three_pairs) {
    RUN_OK("for _, how in ipairs{'create', 'append', 'reverse', 'hash'} do\n"
           "  local n = 50\n"
           "  local function v() return make(n, how, function() return rnd() end) end\n"
           "  local r, m1, m2, m3 = v(), v(), v(), v()\n"
           "  local t1, t2, t3 = rnd(), rnd(), rnd()\n"
           "  local e = copy(r, n)\n"
           "  for l = 3, 40 do e[l] = e[l] - t1 * m1[l] end\n"
           "  sos.la.sub(r, 3, 40, t1, m1)\n"
           "  same(e, r, n)\n"
           "  for l = 1, n do e[l] = e[l] - (t1 * m1[l] + t2 * m2[l]) end\n"
           "  sos.la.sub(r, 1, n, t1, m1, t2, m2)\n"
           "  same(e, r, n)\n"
           "  for l = 2, n do e[l] = e[l] - (t1 * m1[l] + t2 * m2[l] + t3 * m3[l]) end\n"
           "  sos.la.sub(r, 2, n, t1, m1, t2, m2, t3, m3)\n"
           "  same(e, r, n)\n"
           "  for l = 1, n do e[l] = e[l] - t2 * e[l] end\n"
           "  sos.la.sub(r, 1, n, t2, r)\n"
           "  same(e, r, n)\n"
           "  sos.la.sub(r, 5, 4, t1, m1)\n"
           "  same(e, r, n)\n"
           "end\n"
           "return true");
}

TEST(comb_gives_the_lua_bits) {
    RUN_OK("for _, how in ipairs{'create', 'append', 'reverse', 'hash'} do\n"
           "  local n = 30\n"
           "  local vs, cs = {}, {}\n"
           "  for k = 1, 8 do vs[k] = make(n, how, function() return rnd() end) cs[k] = rnd() end\n"
           "  for pairs = 1, 8 do\n"
           "    local d = make(n, how, function() return 0 end)\n"
           "    local e = copy(d, n)\n"
           "    for l = 1, n do\n"
           "      local s = cs[1] * vs[1][l]\n"
           "      for k = 2, pairs do s = s + cs[k] * vs[k][l] end\n"
           "      e[l] = s\n"
           "    end\n"
           "    local args = {}\n"
           "    for k = 1, pairs do args[2 * k - 1], args[2 * k] = cs[k], vs[k] end\n"
           "    sos.la.comb(d, 1, n, table.unpack(args))\n"
           "    same(e, d, n)\n"
           "  end\n"
           "  local v, s = vs[1], rnd()\n"
           "  local e = copy(v, n)\n"
           "  for l = 1, n do e[l] = e[l] * s end\n"
           "  sos.la.comb(v, 1, n, s, v)\n"
           "  same(e, v, n)\n"
           "end\n"
           "return true");
}

TEST(gather_and_gdot_give_the_lua_bits) {
    RUN_OK("for _, how in ipairs{'create', 'append', 'reverse', 'hash'} do\n"
           "  local n, m = 40, 60\n"
           "  local w = make(n, how, function() return rnd() end)\n"
           "  local src = make(m, how, function() return rnd() end)\n"
           "  local idx = make(n, how, function() return math.random(1, m) end)\n"
           "  idx[3] = 7.0\n"
           "  local x1 = make(n, how, function() return rnd() end)\n"
           "  local x2 = make(n, how, function() return rnd() end)\n"
           "  local c = rnd()\n"
           "  local d = make(n, how, function() return 0.0 end)\n"
           "  local e = copy(d, n)\n"
           "  for j = 1, n do e[j] = c * w[j] * src[math.tointeger(idx[j])] end\n"
           "  sos.la.gather(d, c, w, src, idx, n)\n"
           "  same(e, d, n)\n"
           "  local s1, s2 = 0.0, 0.0\n"
           "  for j = 1, n do\n"
           "    local u = c * w[j] * src[math.tointeger(idx[j])]\n"
           "    s1 = s1 + u * x1[j]\n"
           "    s2 = s2 + u * x2[j]\n"
           "  end\n"
           "  local g1, g2 = sos.la.gdot(c, w, src, idx, n, x1, x2)\n"
           "  assert(g1 == s1 and g2 == s2, 'two sums')\n"
           "  local g = sos.la.gdot(c, w, src, idx, n, x1)\n"
           "  assert(g == s1 and select('#', sos.la.gdot(c, w, src, idx, n, x1)) == 1, 'one sum')\n"
           "end\n"
           "return true");
}

TEST(bad_arguments_are_refused) {
    char out[256];
    CHECK(!run("sos.la.sub({1, 2}, 1, 3, 2, {1, 2, 3})", out, sizeof(out)));
    CHECK(strstr(out, "element 3 of argument #1 isn't a number") != NULL);
    CHECK(!run("sos.la.comb({1}, 1, 1, 2, {'a'})", out, sizeof(out)));
    CHECK(strstr(out, "element 1 of argument #5 isn't a number") != NULL);
    CHECK(!run("sos.la.comb({1}, 1, 1, 2)", out, sizeof(out)));
    CHECK(strstr(out, "pairs of a number and a vector") != NULL);
    CHECK(!run("sos.la.sub({1}, 0, 1, 2, {1})", out, sizeof(out)));
    CHECK(strstr(out, "starts at 1") != NULL);
    CHECK(!run("sos.la.gather({0}, 1, {1}, {1}, {1.5}, 1)", out, sizeof(out)));
    CHECK(strstr(out, "element 1 of argument #5 isn't an integer") != NULL);
    CHECK(!run("sos.la.gather({0}, 1, {1}, {1}, {2}, 1)", out, sizeof(out)));
    CHECK(strstr(out, "element 2 of argument #4 isn't a number") != NULL);
    // Raw access: a metatable's __index isn't consulted.
    CHECK(!run("local v = setmetatable({}, {__index = function() return 1 end}) "
               "sos.la.comb({0}, 1, 1, 1, v)", out, sizeof(out)));
    CHECK(strstr(out, "isn't a number") != NULL);
}

TEST(floats_hold_single_precision_numbers) {
    RUN_OK("local v = sos.la.floats(3)\n"
           "assert(#v == 3 and v[1] == 0.0 and v[3] == 0.0 and math.type(v[2]) == 'float')\n"
           "v[1] = 0.1; v[2] = 7\n"
           "assert(v[1] == f32(0.1) and v[1] ~= 0.1, 'rounded to single precision')\n"
           "assert(v[2] == 7.0 and math.type(v[2]) == 'float')\n"
           "assert(v[0] == nil and v[4] == nil and v.x == nil and v[1.5] == nil, 'nil outside')\n"
           "assert(#sos.la.floats(0) == 0)\n"
           "return true");
    char out[256];
    CHECK(!run("local v = sos.la.floats(3) v[4] = 1", out, sizeof(out)));
    CHECK(strstr(out, "index outside floats of 3") != NULL);
    CHECK(!run("local v = sos.la.floats(3) v[1] = 'x'", out, sizeof(out)));
    CHECK(strstr(out, "number expected") != NULL);
    CHECK(!run("sos.la.floats(-1)", out, sizeof(out)));
    CHECK(strstr(out, "n must be from 0") != NULL);
}

TEST(vector_functions_into_floats_compute_in_single_precision) {
    // The destination decides: floats, single precision (tables and floats both read as
    // singles); a table, double precision whatever the operands.
    RUN_OK("local n = 40\n"
           "local function t() return make(n, 'create', function() return rnd() end) end\n"
           "local a, b, c, d = t(), t(), t(), t()\n"
           "local fb, fc = floats_of(b, n), floats_of(c, n)\n"
           "local s1, s2, s3 = rnd(), rnd(), rnd()\n"
           "local r = floats_of(a, n)\n"
           "local e = {}\n"
           "for l = 1, n do e[l] = f32(a[l]) end\n"
           "for l = 2, 30 do e[l] = f32(e[l] - f32(f32(f32(s1) * f32(b[l])) + f32(f32(s2) * f32(c[l])))) end\n"
           "sos.la.sub(r, 2, 30, s1, fb, s2, c)\n"
           "same(e, r, n)\n"
           "for l = 1, n do\n"
           "  e[l] = f32(f32(f32(f32(s1) * f32(a[l])) + f32(f32(s2) * f32(b[l]))) + f32(f32(s3) * f32(c[l])))\n"
           "end\n"
           "sos.la.comb(r, 1, n, s1, a, s2, fb, s3, fc)\n"
           "same(e, r, n)\n"
           // into a table: doubles, with the floats read as they are
           "local dd = t()\n"
           "local de = copy(dd, n)\n"
           "for l = 1, n do de[l] = de[l] - s1 * fb[l] end\n"
           "sos.la.sub(dd, 1, n, s1, fb)\n"
           "same(de, dd, n)\n"
           // gather and gdot: src floats
           "local idx = make(n, 'create', function() return math.random(1, n) end)\n"
           "local g = sos.la.floats(n)\n"
           "local ge = {}\n"
           "for j = 1, n do ge[j] = f32(f32(f32(s1) * f32(a[j])) * fb[idx[j]]) end\n"
           "sos.la.gather(g, s1, a, fb, idx, n)\n"
           "same(ge, g, n)\n"
           "local x1, x2 = 0.0, 0.0\n"
           "for j = 1, n do\n"
           "  local u = f32(f32(f32(s1) * f32(a[j])) * fb[idx[j]])\n"
           "  x1 = f32(x1 + f32(u * f32(c[j])))\n"
           "  x2 = f32(x2 + f32(u * f32(d[j])))\n"
           "end\n"
           "local y1, y2 = sos.la.gdot(s1, a, fb, idx, n, c, d)\n"
           "assert(y1 == x1 and y2 == x2, 'gdot in single precision')\n"
           "return true");
    char out[256];
    CHECK(!run("sos.la.sub(sos.la.floats(2), 1, 3, 1, {1, 2, 3})", out, sizeof(out)));
    CHECK(strstr(out, "index 3 is outside argument #1 (floats of 2)") != NULL);
    CHECK(!run("sos.la.gather({0}, 1, {1}, {1}, sos.la.floats(1), 1)", out, sizeof(out)));
    CHECK(strstr(out, "argument #5 holds floats, not integers") != NULL);
    CHECK(!run("sos.la.comb({0}, 1, 1, 1, 'x')", out, sizeof(out)));
    CHECK(strstr(out, "table or floats expected") != NULL);
}

TEST(all_floats_take_the_plain_loops_with_the_same_bits) {
    // Every vector floats and the range inside all: sub's and comb's plain loops, against the
    // Lua rounded at each step; a range past one vector's end takes the checked loop and fails.
    RUN_OK("local n = 50\n"
           "local function t() return make(n, 'create', function() return rnd() end) end\n"
           "local a, b, c, d = t(), t(), t(), t()\n"
           "local fa, fb, fc, fd = floats_of(a, n), floats_of(b, n), floats_of(c, n), floats_of(d, n)\n"
           "local s1, s2, s3 = f32(rnd()), f32(rnd()), f32(rnd())\n"
           "local e = {}\n"
           "for l = 1, n do e[l] = fa[l] end\n"
           "for l = 4, 45 do e[l] = f32(e[l] - f32(s1 * fb[l])) end\n"
           "sos.la.sub(fa, 4, 45, s1, fb)\n"
           "same(e, fa, n)\n"
           "for l = 1, n do e[l] = f32(e[l] - f32(f32(s1 * fb[l]) + f32(s2 * fc[l]))) end\n"
           "sos.la.sub(fa, 1, n, s1, fb, s2, fc)\n"
           "same(e, fa, n)\n"
           "for l = 2, n do\n"
           "  e[l] = f32(e[l] - f32(f32(f32(s1 * fb[l]) + f32(s2 * fc[l])) + f32(s3 * fd[l])))\n"
           "end\n"
           "sos.la.sub(fa, 2, n, s1, fb, s2, fc, s3, fd)\n"
           "same(e, fa, n)\n"
           "for l = 1, n do e[l] = f32(e[l] - f32(s2 * e[l])) end\n"
           "sos.la.sub(fa, 1, n, s2, fa)\n"
           "same(e, fa, n)\n"
           "for l = 3, n do e[l] = f32(f32(f32(s1 * fb[l]) + f32(s2 * fc[l])) + f32(s3 * fa[l])) end\n"
           "sos.la.comb(fa, 3, n, s1, fb, s2, fc, s3, fa)\n"
           "same(e, fa, n)\n"
           "sos.la.sub(fa, 5, 4, s1, fb)\n"
           "same(e, fa, n)\n"
           "local ok = pcall(sos.la.sub, fa, 1, n, s1, sos.la.floats(n - 1))\n"
           "return not ok");
}

TEST(getcol_and_setcol_copy_a_column) {
    RUN_OK("local n = 6\n"
           "local a = {}\n"
           "for i = 1, n do\n"
           "  a[i] = i % 2 == 0 and floats_of(make(n, 'create', function(j) return i * 10 + j end), n)\n"
           "         or make(n, 'hash', function(j) return i * 10 + j + 0.5 end)\n"
           "end\n"
           "local d = {}\n"
           "sos.la.getcol(d, a, 3, 2, 5)\n"
           "assert(d[1] == nil and d[2] == 23 and d[3] == 33.5 and d[5] == 53.5 and d[6] == nil)\n"
           "local f = sos.la.floats(n)\n"
           "sos.la.getcol(f, a, 4, 1, n)\n"
           "assert(f[1] == 14.5 and f[2] == 24 and f[6] == 64)\n"
           "sos.la.setcol(a, 2, {0.25, 1.25, 2.25, 3.25, 4.25, 5.25}, 2, 4)\n"
           "assert(a[1][2] == 12.5 and a[2][2] == 1.25 and a[3][2] == 2.25 and a[4][2] == 3.25\n"
           "       and a[5][2] == 52.5)\n"
           "sos.la.setcol(a, 1, f, 1, n)\n"
           "for i = 1, n do assert(a[i][1] == f[i]) end\n"
           "return true");
    char out[256];
    CHECK(!run("sos.la.getcol({}, {{1}, 'x'}, 1, 1, 2)", out, sizeof(out)));
    CHECK(strstr(out, "row 2 of argument #2 isn't a table or floats") != NULL);
    CHECK(!run("sos.la.setcol({sos.la.floats(2)}, 3, {1}, 1, 1)", out, sizeof(out)));
    CHECK(strstr(out, "outside") != NULL);
}

TEST(lu_and_solve_on_floats_rows_compute_in_single_precision) {
    RUN_OK("local n = 30\n"
           "local a = matrix(n, function(i, j) return (j == 1 and i % 5 == 0) and 0.5 or rnd() end)\n"
           "for i = 1, n do for j = 1, n do a[i][j] = f32(a[i][j]) end end\n"
           "local fa = {}\n"
           "for i = 1, n do fa[i] = floats_of(a[i], n) end\n"
           "local b = make(n, 'create', function() return rnd() end)\n"
           "local b2 = copy(b, n)\n"
           "local p1 = assert(ref_lu(a, n, nil, f32))\n"
           "local p2 = assert(sos.la.lu(fa, n))\n"
           "same(p1, p2, n)\n"
           "for i = 1, n do same(a[i], fa[i], n) end\n"
           "ref_solve(a, n, p1, b, f32)\n"
           "sos.la.solve(fa, n, p2, b2)\n"
           "same(b, b2, n)\n"
           // and b as floats
           "local b3 = floats_of(make(n, 'create', function(i) return i end), n)\n"
           "local b4 = make(n, 'create', function(i) return i + 0.0 end)\n"
           "sos.la.solve(fa, n, p2, b3)\n"
           "ref_solve(a, n, p1, b4, f32)\n"
           "return same(b4, b3, n)");
    char out[256];
    CHECK(!run("sos.la.lu({sos.la.floats(2), {1, 2}}, 2)", out, sizeof(out)));
    CHECK(strstr(out, "row 2 isn't floats, as row 1 is") != NULL);
    CHECK(!run("sos.la.lu({sos.la.floats(2), sos.la.floats(1)}, 2)", out, sizeof(out)));
    CHECK(strstr(out, "row 2 holds 1 floats, fewer than 2") != NULL);
}

TEST(a_long_factorization_stops_when_the_script_is_stopped) {
    char out[256];
    // a check per row of the scaling pass (80), per column, and per row eliminated
    ticks = 0;
    stop_after = 30;                    // in the scaling pass
    CHECK(!run("local a = matrix(80, function(i, j) return rnd() end) sos.la.lu(a, 80)",
               out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 30u);
    ticks = 0;
    stop_after = 200;                   // in the elimination
    CHECK(!run("local a = matrix(80, function(i, j) return rnd() end) sos.la.lu(a, 80)",
               out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 200u);
    stop_after = 0;
    RUN_OK("local a = matrix(3, function(i, j) return i == j and 1 or 0 end) "
           "return sos.la.lu(a, 3) ~= nil");
}

TEST(a_long_solve_stops_when_the_script_is_stopped) {
    char out[256];
    CHECK(run("A = matrix(80, function(i, j) return rnd() end) P = sos.la.lu(A, 80) "
              "return P ~= nil", out, sizeof(out)));
    ticks = 0;
    stop_after = 100;                   // a check per row of each pass: in the back pass
    CHECK(!run("local b = {} for i = 1, 80 do b[i] = i end sos.la.solve(A, 80, P, b)",
               out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 100u);
    ticks = 0;
    stop_after = 1;                     // the vector loops: every 8192 elements
    CHECK(!run("local r, m = {}, {} for i = 1, 20000 do r[i], m[i] = 1.0, 2.0 end "
               "sos.la.sub(r, 1, 20000, 0.5, m)", out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    stop_after = 0;
    RUN_OK("A, P = nil, nil return true");
}

TEST(a_bad_element_of_a_row_names_the_row_and_its_argument) {
    char out[256];
    CHECK(!run("sos.la.getcol({}, {{1}, {'x'}}, 1, 1, 2)", out, sizeof(out)));
    CHECK(strstr(out, "element 1 of row 2 of argument #2 isn't a number") != NULL);
    CHECK(!run("sos.la.getcol({}, {sos.la.floats(1)}, 3, 1, 1)", out, sizeof(out)));
    CHECK(strstr(out, "index 3 is outside row 1 of argument #2 (floats of 1)") != NULL);
    CHECK(!run("sos.la.setcol({{1}, 5}, 1, {1, 2}, 1, 2)", out, sizeof(out)));
    CHECK(strstr(out, "row 2 of argument #1 isn't a table or floats") != NULL);
    CHECK(!run("sos.la.getcol({}, {{1}}, 1, 1, 1) sos.la.comb({'x'}, 1, 1, 1, {'y'})", out,
               sizeof(out)));
    CHECK(strstr(out, "element 1 of argument #5 isn't a number") != NULL);
}

TEST(mv_gives_the_lua_bits) {
    // Rows and vectors made every way; three pairs, a range inside the rows, n short of a row:
    // the Lua's sums, and d untouched outside the range.
    RUN_OK("for _, how in ipairs{'create', 'append', 'reverse', 'hash'} do\n"
           "  local m, n = 30, 25\n"
           "  local a = make(m, 'create', function(i)\n"
           "    return make(n + 3, how, function(j) return (i + j) % 9 == 0 and 2 or rnd() end) end)\n"
           "  local x, d, e = {}, {}, {}\n"
           "  for k = 1, 3 do\n"
           "    x[k] = make(n, how, function() return rnd() end)\n"
           "    d[k] = make(m, how, function() return -1.0 end)\n"
           "    e[k] = copy(d[k], m)\n"
           "    for i = 4, 27 do\n"
           "      local s = 0.0\n"
           "      for j = 1, n do s = s + a[i][j] * x[k][j] end\n"
           "      e[k][i] = s\n"
           "    end\n"
           "  end\n"
           "  sos.la.mv(d[1], a, x[1], 4, 27, n, d[2], x[2], d[3], x[3])\n"
           "  for k = 1, 3 do same(e[k], d[k], m) end\n"
           "  sos.la.mv(d[1], a, x[1], 5, 4, n)\n"     // an empty range changes nothing
           "  same(e[1], d[1], m)\n"
           "end\n"
           "return true");
}

TEST(mv_into_floats_computes_in_single_precision) {
    // Floats rows, x and d: the plain loops; table rows or x: the checked loop; both the Lua with
    // each step rounded to single. Into a table: doubles, the floats read as they are.
    RUN_OK("local m, n = 20, 30\n"
           "local a = matrix(n, function() return rnd() end)\n"
           "local fa = {}\n"
           "for i = 1, m do fa[i] = floats_of(a[i], n) end\n"
           "local x = make(n, 'create', function() return rnd() end)\n"
           "local fx = floats_of(x, n)\n"
           "local e, de = {}, {}\n"
           "for i = 1, m do\n"
           "  local s, ds = 0.0, 0.0\n"
           "  for j = 1, n do\n"
           "    s = f32(s + f32(f32(a[i][j]) * f32(x[j])))\n"
           "    ds = ds + fa[i][j] * x[j]\n"
           "  end\n"
           "  e[i], de[i] = s, ds\n"
           "end\n"
           "local d1, d2, d3 = sos.la.floats(m), sos.la.floats(m), sos.la.floats(m)\n"
           "local dd = make(m, 'create', function() return 0.0 end)\n"
           "sos.la.mv(d1, fa, fx, 1, m, n, d2, x, dd, x)\n"
           "same(e, d1, m)\n"
           "same(e, d2, m)\n"
           "same(de, dd, m)\n"
           "sos.la.mv(d3, a, fx, 1, m, n)\n"
           "return same(e, d3, m)");
}

TEST(mv_takes_eight_pairs_mixed_rows_and_empty_sums) {
    // Eight pairs, d alternately a table and floats; rows of a mixing tables and floats; rows
    // from 3; n = 0 gives 0.0 (a float).
    RUN_OK("local m, n = 12, 9\n"
           "local a = {}\n"
           "for i = 1, m do\n"
           "  local r = make(n, 'create', function() return rnd() end)\n"
           "  a[i] = i % 3 == 0 and floats_of(r, n) or r\n"
           "end\n"
           "local args, x, d = {}, {}, {}\n"
           "for k = 1, 8 do\n"
           "  x[k] = make(n, 'create', function() return rnd() end)\n"
           "  d[k] = k % 2 == 0 and sos.la.floats(m)\n"
           "    or make(m, 'create', function() return 0.0 end)\n"
           "  if k > 1 then args[#args + 1] = d[k] args[#args + 1] = x[k] end\n"
           "end\n"
           "sos.la.mv(d[1], a, x[1], 3, m, n, table.unpack(args))\n"
           "for k = 1, 8 do\n"
           "  local R = k % 2 == 0 and f32 or same_number\n"
           "  for i = 1, m do\n"
           "    local s = 0.0\n"
           "    if i >= 3 then for j = 1, n do s = R(s + R(R(a[i][j]) * R(x[k][j]))) end end\n"
           "    assert(d[k][i] == s, ('pair %d row %d'):format(k, i))\n"
           "  end\n"
           "end\n"
           "local e = {}\n"
           "sos.la.mv(e, a, x[1], 1, 2, 0)\n"
           "return e[1] == 0.0 and math.type(e[2]) == 'float'");
}

TEST(mv_refuses_bad_arguments_and_stops) {
    char out[256];
    CHECK(!run("local x = {1, 2} sos.la.mv(x, {{1, 2}, {3, 4}}, x, 1, 2, 2)", out, sizeof(out)));
    CHECK(strstr(out, "a d can't be one of the x") != NULL);
    CHECK(!run("local x, d = {1}, {0} sos.la.mv(d, {{1}}, x, 1, 1, 1, x, d)", out, sizeof(out)));
    CHECK(strstr(out, "a d can't be one of the x") != NULL);
    CHECK(!run("sos.la.mv({0}, {{1}}, {1}, 1, 1, 1, {0})", out, sizeof(out)));
    CHECK(strstr(out, "pairs of d and x") != NULL);
    CHECK(!run("sos.la.mv({0}, {{1}}, {1}, 1, 2, 1)", out, sizeof(out)));
    CHECK(strstr(out, "row 2 of argument #2 isn't a table or floats") != NULL);
    CHECK(!run("sos.la.mv({0}, {{1}}, {1, 2}, 1, 1, 2)", out, sizeof(out)));
    CHECK(strstr(out, "element 2 of row 1 of argument #2 isn't a number") != NULL);
    CHECK(!run("sos.la.mv({0}, {{1, 2}}, {1}, 1, 1, 2)", out, sizeof(out)));
    CHECK(strstr(out, "element 2 of argument #3 isn't a number") != NULL);
    CHECK(!run("sos.la.mv(sos.la.floats(2), {sos.la.floats(2), sos.la.floats(2), "
               "sos.la.floats(2)}, sos.la.floats(2), 1, 3, 2)", out, sizeof(out)));
    CHECK(strstr(out, "index 3 is outside argument #1 (floats of 2)") != NULL);
    // a range ending at math.maxinteger: no overflow, the one row there read
    RUN_OK("local d = {} sos.la.mv(d, {[math.maxinteger] = {3}}, {2}, math.maxinteger, "
           "math.maxinteger, 1) return d[math.maxinteger] == 6.0");
    // a stop check per row
    ticks = 0;
    stop_after = 7;
    CHECK(!run("local a = matrix(20, function() return 1.0 end) "
               "local x = make(20, 'create', function() return 1.0 end) "
               "sos.la.mv({}, a, x, 1, 20, 20)", out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 7u);
    stop_after = 0;
}

TEST(floats_take_only_number_keys) {
    RUN_OK("local f = sos.la.floats(3) f[2] = 5 return f['2'] == nil and f[2] == 5 "
           "and f[2.0] == 5");
    char out[256];
    CHECK(!run("local f = sos.la.floats(3) f['2'] = 1", out, sizeof(out)));
    CHECK(strstr(out, "index outside floats of 3") != NULL);
}

// lu() with a collection at each place in turn: the same factors, or a missing row is named.
TEST(lu_holds_through_a_collection) {
    static const char *const kinds[] = {"local function row(i) local r = table.create(6) "
        "for j = 1, 6 do r[j] = (i * i * 7 + j * j * j * 3 + i * j) % 11 + 0.5 end return r end ",
        "local function row(i) local r = sos.la.floats(6) "
        "for j = 1, 6 do r[j] = (i * i * 7 + j * j * j * 3 + i * j) % 11 + 0.5 end return r end "};
    for (unsigned k = 0; k < 2; k++) {
        char code[1024], out[256];
        unsigned whole = 0;
        for (unsigned at = 1; at <= 12; at++) {
            snprintf(code, sizeof(code), "%s"
                     "local a, b = setmetatable({}, {__mode = 'v'}), {} "
                     "for i = 1, 6 do a[i] = row(i) b[i] = row(i) end "
                     "local want = sos.la.lu(b, 6) "
                     "local indx = {} "
                     "collect_at(%u) local got = sos.la.lu(a, 6, indx) collect_at(0) "
                     "for i = 1, 6 do if got[i] ~= want[i] then return 'indx ' .. i end end "
                     "return true", kinds[k], at);
            bool ok = run(code, out, sizeof(out));
            collect_at = 0;
            CHECK(ok ? !strcmp(out, "true") : strstr(out, "row 1 isn't") != NULL);
            whole += ok;
        }
        CHECK(whole >= 6);
    }
}

TEST(a_range_may_end_at_the_last_integer) {
    RUN_OK("local m = math.maxinteger local d, v = {[m] = 5}, {[m] = 2} "
           "sos.la.sub(d, m, m, 2, v) return d[m] == 1.0");
    RUN_OK("local m = math.maxinteger local d, v = {}, {[m] = 2} "
           "sos.la.comb(d, m, m, 3, v) return d[m] == 6.0");
}

static int l_collect_at(lua_State *l) {
    collect_at = (unsigned)luaL_checkinteger(l, 1);
    return 0;
}

TEST_MAIN(
    L = lua_newstate(alloc, NULL, 1);
    lua_pushcfunction(L, l_collect_at);
    lua_setglobal(L, "collect_at");
    luaL_requiref(L, "_G", luaopen_base, 1);
    luaL_requiref(L, "string", luaopen_string, 1);
    luaL_requiref(L, "table", luaopen_table, 1);
    luaL_requiref(L, "math", luaopen_math, 1);
    lua_pop(L, 4);
    lua_newtable(L);
    lua_la_push(L);
    lua_setfield(L, -2, "la");
    lua_setglobal(L, "sos");
    if (luaL_dostring(L, PRELUDE) != LUA_OK) {
        printf("prelude: %s\n", lua_tostring(L, -1));
        return 1;
    }
    RUN(lu_and_solve_give_the_lua_bits);
    RUN(lu_fills_the_indx_given_and_reads_integers);
    RUN(a_singular_matrix_is_reported_as_the_lua_does);
    RUN(lu_needs_rows_in_the_array_part);
    RUN(sub_gives_the_lua_bits_with_one_two_and_three_pairs);
    RUN(comb_gives_the_lua_bits);
    RUN(gather_and_gdot_give_the_lua_bits);
    RUN(bad_arguments_are_refused);
    RUN(floats_hold_single_precision_numbers);
    RUN(vector_functions_into_floats_compute_in_single_precision);
    RUN(all_floats_take_the_plain_loops_with_the_same_bits);
    RUN(getcol_and_setcol_copy_a_column);
    RUN(lu_and_solve_on_floats_rows_compute_in_single_precision);
    RUN(a_long_factorization_stops_when_the_script_is_stopped);
    RUN(a_long_solve_stops_when_the_script_is_stopped);
    RUN(a_bad_element_of_a_row_names_the_row_and_its_argument);
    RUN(floats_take_only_number_keys);
    RUN(mv_gives_the_lua_bits);
    RUN(mv_into_floats_computes_in_single_precision);
    RUN(mv_takes_eight_pairs_mixed_rows_and_empty_sums);
    RUN(mv_refuses_bad_arguments_and_stops);
    RUN(lu_holds_through_a_collection);
    RUN(a_range_may_end_at_the_last_integer);
    lua_close(L);
)
