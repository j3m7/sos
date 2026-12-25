// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One line at the Lua prompt (see lua_repl.h).

#include "lua/lua_repl.h"

#include <string.h>

#include "lauxlib.h"

// The script's output: src/lua/lua_core1.c (lua_port.h declares it for the Lua sources).
void sos_lua_write(const char *s, size_t len);

typedef struct {
    const char *line;
    lua_CFunction print;
    bool (*stopping)(void);
    bool more;                          // the statement goes on in the next line
} repl_t;

static void say(const char *msg) {
    sos_lua_write(msg, strlen(msg));
    sos_lua_write("\n", 1);
}

// Print what a line returned (the values from `base` + 1 up).
static void repl_print(lua_State *L, int base, lua_CFunction print) {
    int n = lua_gettop(L) - base;
    if (n <= 0)
        return;
    lua_pushcfunction(L, print);
    lua_insert(L, base + 1);
    if (lua_pcall(L, n, 0, 0) != LUA_OK) {          // a __tostring that fails, say
        const char *msg = lua_tostring(L, -1);
        sos_lua_write("error printing the result: ", 27);
        say(msg ? msg : "?");
    }
}

static void repl_error(lua_State *L, const repl_t *r) {
    if (!r->stopping()) {
        size_t len;
        const char *msg = lua_tolstring(L, -1, &len);
        if (!msg)
            msg = "(error object is not a string)", len = strlen(msg);
        sos_lua_write(msg, len);
        sos_lua_write("\n", 1);
    }
    lua_pop(L, 1);
}

// The line, under lua_pcall (lua_repl_line). Stack: 1 = message handler, 2 = the unfinished
// statement (nil: none), 3 = the repl_t. Returns the unfinished statement as it is now.
static int l_line(lua_State *L) {
    repl_t *r = lua_touserdata(L, 3);
    lua_settop(L, 2);
    size_t plen;
    lua_tolstring(L, 2, &plen);                     // nil: none (plen 0)
    int status;
    if (plen == 0) {                                // try it as an expression first
        const char *ret = lua_pushfstring(L, "return %s;", r->line);
        status = luaL_loadbufferx(L, ret, strlen(ret), "=stdin", "t");
        if (status == LUA_OK) {
            lua_remove(L, -2);                      // the "return ..." text
            goto run;
        }
        lua_pop(L, 2);
        lua_pushstring(L, r->line);
    } else {
        lua_pushfstring(L, "%s\n%s", lua_tostring(L, 2), r->line);
    }
    size_t len;
    const char *src = lua_tolstring(L, 3, &len);
    status = luaL_loadbufferx(L, src, len, "=stdin", "t");
    if (status == LUA_ERRSYNTAX) {
        size_t mlen;
        const char *msg = lua_tolstring(L, -1, &mlen);
        if (mlen >= 5 && !strcmp(msg + mlen - 5, "<eof>")) {     // not finished yet
            lua_pop(L, 1);
            lua_replace(L, 2);                      // keep the text for the next line
            r->more = true;
            return 1;
        }
    }
    lua_remove(L, 3);                               // the text
    lua_pushnil(L);
    lua_replace(L, 2);                              // nothing unfinished any more
    if (status != LUA_OK) {
        repl_error(L, r);
        lua_settop(L, 2);
        return 1;
    }
run:
    {
        int base = lua_gettop(L) - 1;
        if (lua_pcall(L, 0, LUA_MULTRET, 1) != LUA_OK)
            repl_error(L, r);
        else if (!r->stopping())                    // `pcall(os.exit)`
            repl_print(L, base, r->print);
        lua_settop(L, 2);
    }
    return 1;
}

bool lua_repl_line(lua_State *L, const char *line, lua_CFunction print,
                   bool (*stopping)(void)) {
    repl_t r = {.line = line, .print = print, .stopping = stopping};
    lua_settop(L, 2);
    lua_pushcfunction(L, l_line);                   // none of these four allocates
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_pushlightuserdata(L, &r);
    if (lua_pcall(L, 3, 1, 0) == LUA_OK) {
        lua_replace(L, 2);
        return r.more;
    }
    // The line's own code has its errors caught within, so this is an allocation that failed
    // around it (its text, say): Lua's own message for that is preallocated.
    if (!stopping())
        say(lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "not enough memory");
    lua_settop(L, 1);
    lua_pushnil(L);
    return false;
}
