// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// os.date, and os.time's and sos.time's table form: see lua_date.h.

#include "lua/lua_date.h"

#include <stdbool.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "time/datefmt.h"
#include "time/timeconv.h"
#include "time/tzrule.h"

static void set_int(lua_State *L, const char *name, lua_Integer v) {
    lua_pushinteger(L, v);
    lua_setfield(L, -2, name);
}

void lua_date_push(lua_State *L, const char *fmt, int64_t t, const tzrule_t *zone) {
    if (t < LUA_DATE_MIN || t > LUA_DATE_MAX)
        luaL_error(L, "time out of range (years 1 to 9999)");
    if (*fmt == '!') {
        fmt++;                                  // UTC, as os.date
        zone = NULL;
    }
    if (!strcmp(fmt, "*t")) {
        datefmt_when_t w = datefmt_when(t, zone);
        const timeconv_cal_t *c = &w.cal;
        lua_createtable(L, 0, 9);
        set_int(L, "year", c->year);
        set_int(L, "month", c->month);
        set_int(L, "day", c->day);
        set_int(L, "hour", c->hour);
        set_int(L, "min", c->min);
        set_int(L, "sec", c->sec);
        set_int(L, "wday", c->wday + 1);
        set_int(L, "yday", datefmt_yday(c));
        lua_pushboolean(L, w.dst);
        lua_setfield(L, -2, "isdst");
        return;
    }
    char out[LUA_DATE_OUT_MAX];
    const char *bad;
    int n = datefmt(out, sizeof(out), fmt, t, zone, &bad);
    if (n < 0) {
        if (*bad)
            luaL_error(L, "invalid conversion '%%%c' in a date's format", bad[1] ? bad[1] : ' ');
        luaL_error(L, "date text longer than %d bytes", LUA_DATE_OUT_MAX - 1);
    }
    lua_pushlstring(L, out, (size_t)n);
}

// A field of the table at idx: an integer within +-1e9 (so the sums below can't overflow),
// or def (< 0: required).
static int field(lua_State *L, int idx, const char *name, int def) {
    int type = lua_getfield(L, idx, name);
    int ok = 0;
    lua_Integer v = lua_tointegerx(L, -1, &ok);
    lua_pop(L, 1);
    if (!ok) {
        if (type != LUA_TNIL)
            luaL_error(L, "field '%s' is not an integer", name);
        if (def < 0)
            luaL_error(L, "field '%s' missing in date table", name);
        return def;
    }
    if (v < -1000000000 || v > 1000000000)
        luaL_error(L, "field '%s' is out of range", name);
    return (int)v;
}

// The UTC time of wall time w (calendar seconds, as if UTC) in zone. A wall time that comes twice
// (the clock set back) is the earlier, unless isdst (-1: not given) picks; one the clock skipped
// (set forward) is read with the offset before the change, so it lands that much later.
int64_t lua_date_wall_to_utc(int64_t w, const tzrule_t *zone, int isdst) {
    if (!zone || !zone->dst[0])
        return w - (zone ? zone->std_off : 0);
    int64_t ts = w - zone->std_off, td = w - zone->dst_off;
    bool std_ok = !tzrule_at(zone, ts).dst, dst_ok = tzrule_at(zone, td).dst;
    if (std_ok && dst_ok)
        return isdst == 1 ? td : isdst == 0 ? ts : (ts < td ? ts : td);
    if (std_ok)
        return ts;
    if (dst_ok)
        return td;
    return ts > td ? ts : td;                   // skipped: the smaller offset, the one before
}

int64_t lua_date_from_table(lua_State *L, int idx, const tzrule_t *zone) {
    luaL_checktype(L, idx, LUA_TTABLE);
    int year = field(L, idx, "year", -1), month = field(L, idx, "month", -1);
    int day = field(L, idx, "day", -1), hour = field(L, idx, "hour", 12);
    int min = field(L, idx, "min", 0), sec = field(L, idx, "sec", 0);
    if (year < 1 - 10000 || year > 10000 + 9999)
        luaL_error(L, "time out of range (years 1 to 9999)");
    int64_t t = timeconv_from_tm(year - 1900, month - 1, day, hour, min, sec);
    if (zone) {
        int isdst = -1;
        if (lua_getfield(L, idx, "isdst") != LUA_TNIL)
            isdst = lua_toboolean(L, -1);
        lua_pop(L, 1);
        if (t >= LUA_DATE_MIN && t <= LUA_DATE_MAX)
            t = lua_date_wall_to_utc(t, zone, isdst);
    }
    if (t < LUA_DATE_MIN || t > LUA_DATE_MAX)
        luaL_error(L, "time out of range (years 1 to 9999)");
    return t;
}
