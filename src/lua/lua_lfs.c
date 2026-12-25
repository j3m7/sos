// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See lua_lfs.h.

#include "lua/lua_lfs.h"

#include <stdbool.h>
#include <string.h>

#include "lauxlib.h"

#include "files/openfiles_abi.h"
#include "lua/lua_file.h"
#include "script/script_core1.h"

// --- lfs.dir ------------------------------------------------------------------------------------------------

#define DIRECTORY "lfs.dir"                 // registry: the objects' metatable
enum { PATH = 1, NAMES };                   // an object's values: absolute; a page's names, each with its NUL

typedef struct {
    uint64_t place;                         // where the next page starts (script_list())
    uint32_t id;
    uint32_t at, len;                       // in NAMES
    uint8_t dots;                           // of "." and "..", how many were given
    bool closed;
} dir_t;

// The next page of the directory at `arg` into NAMES; NULL, or why not. No names: the end.
static const char *next_page(lua_State *L, int arg, dir_t *d) {
    const uint8_t *data;
    uint64_t place = d->place;
    uint32_t id = d->id, len;
    int64_t count;
    lua_file_stopped(L);
    lua_getiuservalue(L, arg, PATH);
    script_result_t r = script_list(lua_tostring(L, -1), &place, &id, &data, &len, &count);
    lua_pop(L, 1);
    if (r != SCRIPT_OK)
        return script_error();
    len = len < SCRIPT_REQ_DATA ? len : SCRIPT_REQ_DATA;
    // Each entry is its size (4 bytes), whether it is a directory, and the name: the names alone, in place.
    char *names = (char *)script_job.data;
    uint32_t from = 0, to = 0;
    while (count-- > 0 && len - from > 5) {
        uint32_t n = (uint32_t)strnlen(names + from + 5, len - from - 5);
        memmove(names + to, names + from + 5, n);
        names[to + n] = '\0';
        from += 5 + n + 1;
        to += n + 1;
        if (from >= len)
            break;
    }
    lua_pushlstring(L, names, to);          // may raise: the object is as it was, and the page asked for again
    lua_setiuservalue(L, arg, NAMES);
    d->place = place;
    d->id = id;
    d->at = 0;
    d->len = to;
    return NULL;
}

static void drop(lua_State *L, dir_t *d) {
    d->closed = true;
    lua_pushnil(L);
    lua_setiuservalue(L, 1, NAMES);
}

static int dir_next(lua_State *L) {
    static const char dots[] = "..";
    dir_t *d = luaL_checkudata(L, 1, DIRECTORY);
    luaL_argcheck(L, !d->closed, 1, "closed directory");
    if (d->dots < 2) {
        lua_pushlstring(L, dots, d->dots + 1u);
        d->dots++;
        return 1;
    }
    if (d->at == d->len && d->len) {
        const char *why = next_page(L, 1, d);
        if (why) {
            d->closed = true;
            lua_getiuservalue(L, 1, PATH);
            return luaL_error(L, "cannot read %s: %s", lua_tostring(L, -1), why);
        }
    }
    if (!d->len) {
        drop(L, d);
        return 0;
    }
    lua_getiuservalue(L, 1, NAMES);
    const char *name = lua_tostring(L, -1) + d->at;
    lua_pushstring(L, name);
    d->at += (uint32_t)strlen(name) + 1;
    return 1;
}

static int dir_close(lua_State *L) {
    dir_t *d = luaL_checkudata(L, 1, DIRECTORY);
    if (!d->closed) {
        drop(L, d);
        lua_getiuservalue(L, 1, PATH);
        script_list_close(lua_tostring(L, -1));
    }
    return 0;
}

static int lfs_dir(lua_State *L) {
    const char *name = lua_file_name(L, 1), *why;
    char path[SCRIPT_REQ_PATH_MAX];
    int32_t e;
    lua_settop(L, 1);
    lua_pushcfunction(L, dir_next);
    dir_t *d = lua_newuserdatauv(L, sizeof(*d), NAMES);
    memset(d, 0, sizeof(*d));
    luaL_setmetatable(L, DIRECTORY);
    why = lua_file_path(path, name, &e);
    if (!why) {
        lua_pushstring(L, path);
        lua_setiuservalue(L, 3, PATH);
        why = next_page(L, 3, d);
    }
    if (why)
        return luaL_error(L, "cannot open %s: %s", name, why);
    lua_pushnil(L);
    lua_pushvalue(L, 3);
    return 4;
}

// --- lfs.attributes -----------------------------------------------------------------------------------------

static const char *const members[] = {
    "mode", "dev", "ino", "nlink", "uid", "gid", "rdev", "access", "modification", "change", "size", "permissions",
};
#define MEMBERS (sizeof(members) / sizeof(members[0]))

static void push_member(lua_State *L, const char *name, const sos_stat_t *st) {
    char bits[] = "rwxrwxrwx";
    lua_Integer n = 0;
    switch (name[0]) {
    case 'm':
        if (name[3] == 'i') {               // modification
            n = st->mtime;
            break;
        }
        switch (st->mode & (SOS_S_IFDIR | SOS_S_IFREG | SOS_S_IFLNK)) {
        case SOS_S_IFREG: lua_pushliteral(L, "file"); return;
        case SOS_S_IFDIR: lua_pushliteral(L, "directory"); return;
        case SOS_S_IFLNK: lua_pushliteral(L, "link"); return;
        default:          lua_pushliteral(L, "other"); return;
        }
    case 'p':
        for (int i = 0; i < 9; i++) {
            if (!(st->mode & (0400u >> i)))
                bits[i] = '-';
        }
        lua_pushstring(L, bits);
        return;
    case 'a': case 'c': n = st->mtime; break;       // the card's only time
    case 'i': n = st->ino; break;
    case 'n': n = 1; break;
    case 'u': n = st->uid; break;
    case 'g': n = st->gid; break;
    case 's': n = (lua_Integer)st->size; break;
    default: break;                                 // dev, rdev: one card
    }
    lua_pushinteger(L, n);
}

static int lfs_attributes(lua_State *L) {
    const char *name = lua_file_name(L, 1), *why;
    char path[SCRIPT_REQ_PATH_MAX];
    int32_t e;
    sos_stat_t st;
    memset(&st, 0, sizeof(st));
    why = lua_file_path(path, name, &e);
    if (!why && !lua_file_ask(L, SOS_CALL_STAT, sizeof(st), path, strlen(path), &e))
        why = script_error();
    if (why) {
        luaL_pushfail(L);
        lua_pushfstring(L, "cannot obtain information from file '%s': %s", name, why);
        lua_pushinteger(L, e);
        return 3;
    }
    memcpy(&st, script_job.data, sizeof(st));
    if (lua_isstring(L, 2)) {
        const char *member = lua_tostring(L, 2);
        for (size_t i = 0; i < MEMBERS; i++) {
            if (!strcmp(members[i], member)) {
                push_member(L, member, &st);
                return 1;
            }
        }
        return luaL_error(L, "invalid attribute name '%s'", member);
    }
    lua_settop(L, 2);
    if (!lua_istable(L, 2))
        lua_createtable(L, 0, MEMBERS);
    for (size_t i = 0; i < MEMBERS; i++) {
        lua_pushstring(L, members[i]);
        push_member(L, members[i], &st);
        lua_rawset(L, -3);
    }
    return 1;
}

// The same, since no link is followed; where one leads isn't told, as for what is no link.
static int lfs_symlinkattributes(lua_State *L) {
    if (lua_isstring(L, 2) && !strcmp(lua_tostring(L, 2), "target")) {
        lua_file_name(L, 1);
        luaL_pushfail(L);
        lua_pushliteral(L, "could not obtain link target: invalid argument");
        lua_pushinteger(L, SOS_EINVAL);
        return 3;
    }
    return lfs_attributes(L);
}

// --- the rest -----------------------------------------------------------------------------------------------

static int change(lua_State *L, uint32_t number, uint32_t mode) {
    char path[SCRIPT_REQ_PATH_MAX];
    int32_t e;
    const char *why = lua_file_path(path, lua_file_name(L, 1), &e);
    if (!why && lua_file_ask(L, number, mode, path, strlen(path), &e)) {
        lua_pushboolean(L, true);
        return 1;
    }
    luaL_pushfail(L);
    lua_pushstring(L, why ? why : script_error());
    lua_pushinteger(L, e);
    return 3;
}

static int lfs_mkdir(lua_State *L) { return change(L, SOS_CALL_MKDIR, 0775); }
static int lfs_rmdir(lua_State *L) { return change(L, SOS_CALL_RMDIR, 0); }

static int lfs_currentdir(lua_State *L) {
    lua_pushstring(L, script_job.cwd);
    return 1;
}

int lua_lfs_open(lua_State *L) {
    static const luaL_Reg methods[] = {{"next", dir_next}, {"close", dir_close}, {NULL, NULL}};
    static const luaL_Reg lfs[] = {
        {"attributes", lfs_attributes}, {"currentdir", lfs_currentdir}, {"dir", lfs_dir}, {"mkdir", lfs_mkdir},
        {"rmdir", lfs_rmdir}, {"symlinkattributes", lfs_symlinkattributes}, {NULL, NULL},
    };
    luaL_newmetatable(L, DIRECTORY);
    lua_pushcfunction(L, dir_close);
    lua_setfield(L, -2, "__close");
    luaL_newlib(L, methods);
    lua_setfield(L, -2, "__index");
    luaL_newlib(L, lfs);
    return 1;
}
