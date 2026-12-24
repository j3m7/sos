// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Reads script_info.h's records into a Lua table. See lua_info.h.

#include "lua/lua_info.h"

#include <string.h>

#include "lua.h"

typedef struct {
    const uint8_t *p, *end;
} reader_t;

static bool take(reader_t *r, void *out, size_t n) {
    if (n > (size_t)(r->end - r->p))
        return false;
    memcpy(out, r->p, n);
    r->p += n;
    return true;
}

// Store the value on top into the table below it at the next array index.
static void append(lua_State *L) {
    lua_rawseti(L, -2, (lua_Integer)lua_rawlen(L, -2) + 1);
}

// The records, each pushed as key and value and stored with lua_rawset into the table below
// them; one without a name is appended instead (no key pushed). A table's key (if it has one)
// and the table stay on the stack until its '}'.
static bool read_all(lua_State *L, reader_t *r) {
    int depth = 0;
    bool keyed[SCRIPT_INFO_DEPTH + 1] = {false};
    while (r->p < r->end) {
        uint8_t type = *r->p++;
        if (type == '}') {
            if (depth == 0)
                return false;
            if (keyed[depth--])
                lua_rawset(L, -3);
            else
                append(L);
            continue;
        }
        uint8_t n;
        if (!take(r, &n, 1) || n > (size_t)(r->end - r->p))
            return false;
        if (n)
            lua_pushlstring(L, (const char *)r->p, n);
        r->p += n;
        switch (type) {
        case 'i': {
            int64_t v;
            if (!take(r, &v, sizeof(v)))
                return false;
            lua_pushinteger(L, (lua_Integer)v);
            break;
        }
        case 'n': {
            double v;
            if (!take(r, &v, sizeof(v)))
                return false;
            lua_pushnumber(L, (lua_Number)v);
            break;
        }
        case 'b': {
            uint8_t v;
            if (!take(r, &v, 1))
                return false;
            lua_pushboolean(L, v != 0);
            break;
        }
        case 's': {
            uint16_t len;
            if (!take(r, &len, sizeof(len)) || len > (size_t)(r->end - r->p))
                return false;
            lua_pushlstring(L, (const char *)r->p, len);
            r->p += len;
            break;
        }
        case '{':
            if (++depth > SCRIPT_INFO_DEPTH)
                return false;
            keyed[depth] = n != 0;
            lua_newtable(L);
            continue;                           // filled until its '}'
        default:
            return false;
        }
        if (n)
            lua_rawset(L, -3);
        else
            append(L);
    }
    return depth == 0;
}

bool lua_info_push(lua_State *L, const uint8_t *buf, size_t len) {
    // Each open table holds two slots; a record pushes two more.
    if (!lua_checkstack(L, 2 * SCRIPT_INFO_DEPTH + 4))
        return false;
    int top = lua_gettop(L);
    lua_newtable(L);
    reader_t r = {buf, buf + len};
    if (!read_all(L, &r)) {
        lua_settop(L, top);
        return false;
    }
    return true;
}
