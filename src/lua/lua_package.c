// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The package library (lua_package.h). After Lua 5.5's loadlib.c (MIT, Copyright (C) 1994-2026 Lua.org,
// PUC-Rio): the same searcher of package.preload, `require` and messages, without what a board can't use,
// the searchers that open files with C stdio and the loaders of C libraries. cmake/lua-copies.cmake checks
// that loadlib.c is still the one this was made from.

#include "lua/lua_port.h"               // first: the default path

#include "lua/lua_package.h"

#include "lauxlib.h"
#include "lualib.h"

#include "lua/lua_libtick.h"            // require() checks for a stop at every searcher

// package.searchers[1]
static int searcher_preload(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
    if (lua_getfield(L, -1, name) == LUA_TNIL) {
        lua_pushfstring(L, "no field package.preload['%s']", name);
        return 1;
    }
    lua_pushliteral(L, ":preload:");
    return 2;
}

// Asks each of package.searchers for the module: its loader and the loader's data are left on the stack.
// Index 1 is the name, 2 the table of loaded modules, 3 the searchers.
static void find_loader(lua_State *L, const char *name) {
    if (lua_getfield(L, lua_upvalueindex(1), "searchers") != LUA_TTABLE)
        luaL_error(L, "'package.searchers' must be a table");
    luaL_Buffer msg;                    // what each searcher said, for the error
    luaL_buffinit(L, &msg);
    luaL_addstring(&msg, "\n\t");
    for (int i = 1; ; i++) {
        if (lua_rawgeti(L, 3, i) == LUA_TNIL) {
            lua_pop(L, 1);
            luaL_buffsub(&msg, 2);      // the last "\n\t"
            luaL_pushresult(&msg);
            luaL_error(L, "module '%s' not found:%s", name, lua_tostring(L, -1));
        }
        lua_pushstring(L, name);
        lua_call(L, 1, 2);
        if (lua_isfunction(L, -2))
            return;
        if (lua_isstring(L, -2)) {
            lua_pop(L, 1);
            luaL_addvalue(&msg);
            luaL_addstring(&msg, "\n\t");
        } else {
            lua_pop(L, 2);
        }
    }
}

// require(name): the module's value and its loader's data. Upvalue 1: package.
static int l_require(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    lua_settop(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    lua_getfield(L, 2, name);
    if (lua_toboolean(L, -1))
        return 1;                       // loaded already
    lua_pop(L, 1);
    find_loader(L, name);
    lua_rotate(L, -2, 1);               // the data below the loader
    lua_pushvalue(L, 1);
    lua_pushvalue(L, -3);
    lua_call(L, 2, 1);                  // loader(name, data)
    if (!lua_isnil(L, -1))
        lua_setfield(L, 2, name);
    else
        lua_pop(L, 1);
    if (lua_getfield(L, 2, name) == LUA_TNIL) {     // neither it nor the module set a value: true
        lua_pushboolean(L, 1);
        lua_copy(L, -1, -2);
        lua_setfield(L, 2, name);
    }
    lua_rotate(L, -2, 1);
    return 2;
}

int lua_package_open(lua_State *L) {
    lua_createtable(L, 0, 7);
    lua_createtable(L, 2, 0);
    lua_pushcfunction(L, searcher_preload);
    lua_rawseti(L, -2, 1);
    lua_setfield(L, -2, "searchers");
    // The defaults, also where the environment has LUA_PATH: a board has none.
    lua_pushexternalstring(L, LUA_PATH_DEFAULT, sizeof(LUA_PATH_DEFAULT) - 1, NULL, NULL);
    lua_setfield(L, -2, "path");
    lua_pushexternalstring(L, LUA_CPATH_DEFAULT, sizeof(LUA_CPATH_DEFAULT) - 1, NULL, NULL);
    lua_setfield(L, -2, "cpath");
    lua_pushliteral(L, LUA_DIRSEP "\n" LUA_PATH_SEP "\n" LUA_PATH_MARK "\n" LUA_EXEC_DIR "\n" LUA_IGMARK "\n");
    lua_setfield(L, -2, "config");
    luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    lua_setfield(L, -2, "loaded");
    luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
    lua_setfield(L, -2, "preload");
    lua_pushvalue(L, -1);
    lua_pushcclosure(L, l_require, 1);
    lua_setglobal(L, "require");
    return 1;
}
