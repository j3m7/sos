// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.mail (lua_mail.h).

#include "lua/lua_mail.h"

#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"
#include "lua/lua_info.h"
#include "script/script_bridge.h"

CORE1_STATIC_LUA static const lua_mail_ops_t *ops;

// "<account>[/<folder>]" from arguments 1 and 2, pushed.
static const char *push_path(lua_State *L) {
    size_t na, nf = 0;
    const char *account = luaL_checklstring(L, 1, &na);
    const char *folder = luaL_optlstring(L, 2, "", &nf);
    // A '/' in the account would name another folder than the one asked for.
    luaL_argcheck(L, na && strlen(account) == na && !strchr(account, '/'), 1, "not an account's name");
    luaL_argcheck(L, strlen(folder) == nf, 2, "not a folder's name");
    luaL_argcheck(L, na + nf + 2 <= SCRIPT_REQ_PATH_MAX, 2, "name too long");
    return nf ? lua_pushfstring(L, "%s/%s", account, folder) : lua_pushstring(L, account);
}

static uint32_t check_u32(lua_State *L, int arg, const char *what) {
    lua_Integer v = luaL_checkinteger(L, arg);
    luaL_argcheck(L, v > 0 && (lua_Unsigned)v <= UINT32_MAX, arg, what);
    return (uint32_t)v;
}

static uint32_t field_u32(lua_State *L, int t, const char *name) {
    lua_getfield(L, t, name);
    uint32_t v = (uint32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);
    return v;
}

// The iterator's upvalues: the path, the page (script_mail_list()'s table), the last message given.
enum { UP_PATH = 1, UP_PAGE, UP_AT, UPS = UP_AT };

// Push the page after `after`; raises "<path>: <why>", so that a loop never ends as if it had seen
// every message.
static void push_page(lua_State *L, const char *path, uint32_t uidvalidity, uint32_t after) {
    const uint8_t *data;
    uint32_t len;
    const char *why = ops->page(L, path, uidvalidity, after, &data, &len);
    if (why)
        luaL_error(L, "%s: %s", path, why);
    if (!lua_info_push(L, data, len))
        luaL_error(L, "malformed answer from core 0");
}

static int messages_next(lua_State *L) {
    lua_settop(L, 0);
    for (;;) {
        lua_pushvalue(L, lua_upvalueindex(UP_PAGE));                // 1: the page
        if (lua_getfield(L, 1, "messages") != LUA_TTABLE)           // 2: its messages
            return luaL_error(L, "malformed answer from core 0");
        lua_Integer at = lua_tointeger(L, lua_upvalueindex(UP_AT)) + 1;
        if (lua_rawgeti(L, 2, at) == LUA_TTABLE) {                  // 3: this one
            lua_pushinteger(L, at);
            lua_replace(L, lua_upvalueindex(UP_AT));
            lua_getfield(L, 1, "uidvalidity");
            lua_setfield(L, 3, "uidvalidity");
            lua_getfield(L, 1, "dir");
            lua_pushliteral(L, "/");
            lua_getfield(L, 3, "name");
            lua_concat(L, 3);
            lua_setfield(L, 3, "path");
            lua_pushnil(L);
            lua_setfield(L, 3, "name");
            return 1;
        }
        uint32_t after = field_u32(L, 1, "next"), uidvalidity = field_u32(L, 1, "uidvalidity");
        if (!after)
            return 0;                                               // the last page: nil, again and again
        lua_newtable(L);                    // these may be freed first; the rest stays, so that a call
        lua_setfield(L, 1, "messages");     // after a page that failed asks for that page again
        lua_pushinteger(L, 0);
        lua_replace(L, lua_upvalueindex(UP_AT));
        push_page(L, lua_tostring(L, lua_upvalueindex(UP_PATH)), uidvalidity, after);
        lua_replace(L, lua_upvalueindex(UP_PAGE));
        lua_settop(L, 0);
    }
}

static int l_messages(lua_State *L) {
    const char *path = push_path(L);
    push_page(L, path, 0, 0);
    lua_pushinteger(L, 0);
    lua_pushcclosure(L, messages_next, UPS);
    return 1;
}

static int l_move(lua_State *L) {
    uint32_t uidvalidity = check_u32(L, 3, "not a uidvalidity");
    luaL_checktype(L, 4, LUA_TTABLE);
    size_t nt;
    const char *to = luaL_checklstring(L, 5, &nt);
    luaL_argcheck(L, nt && nt <= SCRIPT_MAIL_FOLDER_MAX && strlen(to) == nt, 5, "not a folder's name");
    lua_Unsigned n = lua_rawlen(L, 4);
    luaL_argcheck(L, n >= 1 && n <= SCRIPT_MAIL_MOVE_MAX, 4, "from 1 to 500 messages");
    const char *path = push_path(L);
    uint32_t *uids = lua_newuserdatauv(L, (size_t)n * sizeof(*uids), 0);
    for (lua_Unsigned i = 0; i < n; i++) {
        lua_rawgeti(L, 4, (lua_Integer)i + 1);
        int whole;
        lua_Integer v = lua_tointegerx(L, -1, &whole);
        luaL_argcheck(L, whole && v > 0 && (lua_Unsigned)v <= UINT32_MAX, 4, "not a list of UIDs");
        uids[i] = (uint32_t)v;
        lua_pop(L, 1);
    }
    const uint8_t *data;
    uint32_t len;
    const char *why = ops->move(L, path, uidvalidity, uids, (uint32_t)n, to, &data, &len);
    if (why) {
        lua_pushnil(L);
        lua_pushstring(L, why);
        return 2;
    }
    if (!lua_info_push(L, data, len))
        return luaL_error(L, "malformed answer from core 0");
    return 1;
}

void lua_mail_push(lua_State *L, const lua_mail_ops_t *o) {
    static const luaL_Reg lib[] = {{"messages", l_messages}, {"move", l_move}, {NULL, NULL}};
    ops = o;
    luaL_newlib(L, lib);
}
