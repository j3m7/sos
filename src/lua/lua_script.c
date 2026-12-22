// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script's arguments and its directory on package.path. See lua_script.h.

#include "lua/lua_script.h"

#include <stdbool.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"

size_t lua_script_pack(char *buf, int n, char *const *words) {
    size_t len = 0;
    for (int i = 0; i < n; i++) {
        size_t w = strlen(words[i]) + 1;
        if (buf)
            memcpy(buf + len, words[i], w);
        len += w;
    }
    return len;
}

int lua_script_args(lua_State *L, const char *path, const char *args, size_t len) {
    int n = 0;
    for (size_t at = 0; at < len; at += strlen(args + at) + 1)
        n++;
    luaL_checkstack(L, n + 3, "too many arguments");
    lua_createtable(L, n, 1);
    int arg = lua_gettop(L);
    lua_pushstring(L, path);
    lua_rawseti(L, arg, 0);
    int i = 0;
    for (size_t at = 0; at < len; at += strlen(args + at) + 1) {
        lua_pushstring(L, args + at);           // stays, for the chunk's `...`
        lua_pushvalue(L, -1);
        lua_rawseti(L, arg, ++i);
    }
    lua_pushvalue(L, arg);
    lua_setglobal(L, "arg");
    lua_remove(L, arg);                         // the words stay, in order
    return n;
}

void lua_script_path(lua_State *L, const char *path, const char *home) {
    size_t n = 0;                               // the script's directory (0: in "/")
    bool dir = false;
    const char *slash = path ? strrchr(path, '/') : NULL;
    if (slash) {
        n = (size_t)(slash - path);
        dir = !memchr(path, '?', n) && !memchr(path, ';', n);
    }
    bool lib = home && home[0] == '/' && home[1] && !strpbrk(home, "?;");
    if (!dir && !lib)
        return;
    int top = lua_gettop(L);
    lua_getglobal(L, LUA_LOADLIBNAME);
    if (lua_istable(L, -1) && lua_getfield(L, -1, "path") == LUA_TSTRING) {
        int old = lua_gettop(L);                // package.path, kept for its text
        int parts = 0;
        if (dir) {
            lua_pushlstring(L, path, n);
            const char *d = lua_tostring(L, -1);
            lua_pushfstring(L, "%s/?.lua;%s/?/init.lua", d, d);
            lua_remove(L, -2);
            parts++;
        }
        if (lib) {
            if (parts) {
                lua_pushliteral(L, ";");
                parts++;
            }
            lua_pushfstring(L, "%s/lib/?.lua;%s/lib/?/init.lua", home, home);
            parts++;
        }
        if (*lua_tostring(L, old)) {
            lua_pushliteral(L, ";");
            lua_pushvalue(L, old);
            parts += 2;
        }
        lua_concat(L, parts);
        lua_setfield(L, top + 1, "path");
    }
    lua_settop(L, top);
}

typedef struct {
    const char *path, *args, *home;
    size_t len;
} script_env_t;

// lua_script_call()'s first half, under its lua_pcall: the words are the results.
static int l_env(lua_State *L) {
    const script_env_t *e = lua_touserdata(L, 1);
    lua_script_path(L, e->path, e->home);
    return lua_script_args(L, e->path, e->args, e->len);
}

int lua_script_call(lua_State *L, const char *path, const char *args, size_t len, const char *home,
                    int msgh) {
    script_env_t env = {path, args, home, len};
    int chunk = lua_gettop(L);
    lua_pushcfunction(L, l_env);
    lua_pushlightuserdata(L, &env);
    int r = lua_pcall(L, 1, LUA_MULTRET, 0);
    if (r != LUA_OK)
        return r;
    return lua_pcall(L, lua_gettop(L) - chunk, 0, msgh);
}

// The text of a script that starts with "#!", for lua_load(): "--" first, then the text from its
// second byte.
typedef struct {
    const char *text;                   // the second byte on
    size_t len;
    bool dashes;                        // "--" has been given
} shebang_t;

static const char *shebang_read(lua_State *L, void *ud, size_t *size) {
    (void)L;
    shebang_t *s = ud;
    if (!s->dashes) {
        s->dashes = true;
        *size = 2;
        return "--";
    }
    *size = s->len;
    const char *text = s->text;
    s->len = 0;                         // once: then the end
    return text;
}

int lua_script_load(lua_State *L, const char *src, size_t len, const char *chunk) {
    if (len < 2 || src[0] != '#' || src[1] != '!')
        return luaL_loadbufferx(L, src, len, chunk, "t");
    shebang_t s = {src + 1, len - 1, false};
    return lua_load(L, shebang_read, &s, chunk, "t");
}
