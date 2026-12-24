// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.dir and sos.list (lua_dir.h).

#include "lua/lua_dir.h"

#include <stdbool.h>
#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"
#include "script/script_bridge.h"

#define DIR_ITER "sos.dir.iter"             // registry: the iterator state's metatable

CORE1_STATIC_LUA static lua_dir_page_fn page_fn;
CORE1_STATIC_LUA static lua_dir_close_fn close_fn;

typedef struct {
    char path[SCRIPT_REQ_PATH_MAX];
    uint64_t resume;                        // where the next page starts (fs_dir_tell())
    uint32_t id;                            // the directory's identity
    bool done;                              // the directory's end was reached
    bool closed;                            // the loop ended early: no more pages
    uint32_t at, len;                       // the next entry in `page`, the bytes there
    int64_t left;                           // entries left in `page`
    uint8_t page[SCRIPT_REQ_DATA];
} dir_iter_t;

// Push entry p ({name=, size=, dir=}) and return the one after it.
static const uint8_t *push_entry(lua_State *L, const uint8_t *p) {
    uint32_t size;
    memcpy(&size, p, 4);
    bool dir = p[4];
    const char *name = (const char *)p + 5;
    lua_createtable(L, 0, 3);
    lua_pushstring(L, name);
    lua_setfield(L, -2, "name");
    lua_pushinteger(L, size);
    lua_setfield(L, -2, "size");
    lua_pushboolean(L, dir);
    lua_setfield(L, -2, "dir");
    return p + 5 + strlen(name) + 1;
}

// The next page into it->page; raises on failure.
static void next_page(lua_State *L, dir_iter_t *it) {
    const uint8_t *data;
    uint32_t len;
    int64_t count;
    const char *why = page_fn(L, it->path, &it->resume, &it->id, &data, &len, &count);
    if (why) {
        it->done = true;                    // core 0 holds nothing after a failure
        luaL_error(L, "%s: %s", it->path, why);
    }
    if (!count) {
        it->done = true;
        return;
    }
    if (len > sizeof(it->page))
        len = sizeof(it->page);             // can't happen: a page is at most SCRIPT_REQ_DATA
    memcpy(it->page, data, len);
    it->len = len;
    it->at = 0;
    it->left = count;
}

static int dir_next(lua_State *L) {
    dir_iter_t *it = luaL_checkudata(L, 1, DIR_ITER);
    if (!it->left && !it->done && !it->closed)
        next_page(L, it);
    if (!it->left || it->closed)
        return 0;
    const uint8_t *p = it->page + it->at;
    it->at = (uint32_t)(push_entry(L, p) - it->page);
    it->left--;
    return 1;
}

static int dir_close(lua_State *L) {
    dir_iter_t *it = luaL_checkudata(L, 1, DIR_ITER);
    if (!it->done && !it->closed) {
        it->closed = true;
        close_fn(L, it->path);
    }
    it->closed = true;
    return 0;
}

void lua_dir_init(lua_State *L, lua_dir_page_fn page, lua_dir_close_fn close) {
    page_fn = page;
    close_fn = close;
    luaL_newmetatable(L, DIR_ITER);
    lua_pushcfunction(L, dir_close);
    lua_setfield(L, -2, "__close");
    lua_pop(L, 1);
}

int lua_dir_open(lua_State *L, const char *path) {
    lua_pushcfunction(L, dir_next);
    dir_iter_t *it = lua_newuserdatauv(L, sizeof(*it), 0);
    memset(it, 0, sizeof(*it) - sizeof(it->page));
    luaL_setmetatable(L, DIR_ITER);
    strncpy(it->path, path, sizeof(it->path) - 1);
    it->path[sizeof(it->path) - 1] = '\0';
    next_page(L, it);
    lua_pushnil(L);
    lua_pushvalue(L, -2);
    return 4;
}

int lua_dir_list(lua_State *L, const char *path) {
    uint64_t resume = 0;
    uint32_t id = 0;
    lua_newtable(L);
    lua_Integer n = 0;
    for (;;) {
        const uint8_t *data;
        uint32_t len;
        int64_t count;
        const char *why = page_fn(L, path, &resume, &id, &data, &len, &count);
        if (why) {
            lua_pushnil(L);
            lua_pushstring(L, why);
            return 2;
        }
        if (!count)
            return 1;
        for (int64_t i = 0; i < count; i++) {
            data = push_entry(L, data);
            lua_rawseti(L, -2, ++n);
        }
    }
}
