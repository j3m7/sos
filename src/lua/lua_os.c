// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See lua_os.h.

#include "lua/lua_os.h"

#include <stdio.h>
#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"
#include "files/openfiles_abi.h"
#include "lua/lua_date.h"
#include "lua/lua_file.h"
#include "script/script_bridge.h"
#include "script/script_core1.h"
#include "time/tzrule.h"

CORE1_STATIC_LUA static const lua_os_ops_t *ops;

// --- time ---------------------------------------------------------------------------------------------------

static const tzrule_t *zone(tzrule_t *r) {
    return script_job.tz_name[0] && tzrule_parse(script_job.tz_rule, r, NULL) ? r : NULL;
}

static int64_t now(lua_State *L) {
    int64_t t;
    if (script_time(&t) != SCRIPT_OK)
        luaL_error(L, "the clock isn't set");
    return t;
}

static int os_time(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        lua_pushinteger(L, (lua_Integer)now(L));
        return 1;
    }
    static const char *const fields[] = {"year", "month", "day", "hour", "min", "sec", "yday", "wday", "isdst"};
    tzrule_t r;
    const tzrule_t *z = zone(&r);
    int64_t t = lua_date_from_table(L, 1, z);
    lua_settop(L, 1);
    lua_date_push(L, "*t", t, z);               // the table's fields as they are for that time: no month 13
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        lua_getfield(L, 2, fields[i]);
        lua_setfield(L, 1, fields[i]);
    }
    lua_pushinteger(L, (lua_Integer)t);
    return 1;
}

static int os_date(lua_State *L) {
    const char *format = luaL_optstring(L, 1, "%c");
    int64_t t = lua_isnoneornil(L, 2) ? now(L) : (int64_t)luaL_checkinteger(L, 2);
    tzrule_t r;
    lua_date_push(L, format, t, zone(&r));
    return 1;
}

static int os_difftime(lua_State *L) {
    lua_pushnumber(L, (lua_Number)luaL_checkinteger(L, 1) - (lua_Number)luaL_checkinteger(L, 2));
    return 1;
}

static int os_clock(lua_State *L) {
    lua_pushnumber(L, (lua_Number)ops->ran_us() / 1e6);
    return 1;
}

// --- the script and where it runs ---------------------------------------------------------------------------

static int os_exit(lua_State *L) {
    int status = lua_isboolean(L, 1) ? !lua_toboolean(L, 1) : (int)luaL_optinteger(L, 1, 0);
    return ops->leave(L, status);
}

static int os_getenv(lua_State *L) {
    const char *name = luaL_checkstring(L, 1), *home = script_job.home, *slash = strrchr(home, '/');
    if (slash && !strcmp(name, "HOME"))
        lua_pushstring(L, home);
    else if (slash && !strcmp(name, "USER"))
        lua_pushstring(L, slash + 1);
    else
        luaL_pushfail(L);
    return 1;
}

static int os_setlocale(lua_State *L) {
    static const char *const kinds[] = {"all", "collate", "ctype", "monetary", "numeric", "time", NULL};
    const char *name = luaL_optstring(L, 1, NULL);
    luaL_checkoption(L, 2, "all", kinds);
    if (!name || !*name || !strcmp(name, "C") || !strcmp(name, "POSIX"))
        lua_pushliteral(L, "C");
    else
        luaL_pushfail(L);
    return 1;
}

// No shell to run it: as a shell answers for a command it doesn't have.
static int os_execute(lua_State *L) {
    if (!luaL_optstring(L, 1, NULL)) {
        lua_pushboolean(L, false);
        return 1;
    }
    luaL_pushfail(L);
    lua_pushliteral(L, "exit");
    lua_pushinteger(L, 127);
    return 3;
}

// --- files --------------------------------------------------------------------------------------------------

#if SOS_HAVE_FILES
#define PATHS (2 * SCRIPT_REQ_PATH_MAX)

static int failed(lua_State *L, const char *name, const char *why, int32_t e) {
    luaL_pushfail(L);
    if (name)
        lua_pushfstring(L, "%s: %s", name, why);
    else
        lua_pushstring(L, why);
    lua_pushinteger(L, e);
    return 3;
}

static const char *name_at(lua_State *L, int arg) {
    size_t len;
    const char *s = luaL_checklstring(L, arg, &len);
    luaL_argcheck(L, strlen(s) == len, arg, "the path contains a NUL byte");
    return s;
}

static bool ask(uint32_t number, uint32_t a, uint32_t b, const char *data, size_t len, int32_t *value) {
    const uint8_t *got;
    uint32_t n;
    return script_call(&(script_call_t){number, {a, b}}, data, len, value, &got, &n) == SCRIPT_OK;
}

// On a file or two by path. One in use may be the script's own that it lost hold of: closed, and tried again.
static bool ask_path(lua_State *L, uint32_t number, uint32_t a, const char *data, size_t len, int32_t *value) {
    ops->stopped(L);
    if (ask(number, a, 0, data, len, value))
        return true;
    return *value == SOS_EBUSY && lua_file_close_lost(L) && ask(number, a, 0, data, len, value);
}

static int os_remove(lua_State *L) {
    const char *name = name_at(L, 1);
    char path[SCRIPT_REQ_PATH_MAX];
    int32_t e;
    if (!script_path_to(path, name))
        return failed(L, name, "path too long", SOS_ENAMETOOLONG);
    size_t len = strlen(path);
    if (!ask_path(L, SOS_CALL_UNLINK, 0, path, len, &e) &&
        (e != SOS_EISDIR || !ask_path(L, SOS_CALL_RMDIR, 0, path, len, &e)))
        return failed(L, name, script_error(), e);
    lua_pushboolean(L, true);
    return 1;
}

static int os_rename(lua_State *L) {
    const char *from = name_at(L, 1), *to = name_at(L, 2);
    char paths[PATHS];
    int32_t e;
    if (!script_path_to(paths, from))
        return failed(L, from, "path too long", SOS_ENAMETOOLONG);
    size_t first = strlen(paths);
    char second[SCRIPT_REQ_PATH_MAX];
    if (!script_path_to(second, to))
        return failed(L, to, "path too long", SOS_ENAMETOOLONG);
    size_t len = strlen(second);
    memcpy(paths + first, second, len);
    if (!ask_path(L, SOS_CALL_RENAME, (uint32_t)first, paths, first + len, &e))
        return failed(L, NULL, script_error(), e);
    lua_pushboolean(L, true);
    return 1;
}

// A new empty file in the user's home, or where the script runs: its name is nobody else's then.
static int os_tmpname(lua_State *L) {
    const char *dir = script_job.home[0] ? script_job.home : script_job.cwd;
    char path[SCRIPT_REQ_PATH_MAX];
    int32_t fd = 0, e;
    for (unsigned i = 0; i < 8; i++) {
        uint32_t r;
        ops->stopped(L);
        if (script_random(&r, sizeof(r)) != SCRIPT_OK)
            break;
        int n = snprintf(path, sizeof(path), "%s/lua_%08lx", strcmp(dir, "/") ? dir : "", (unsigned long)r);
        if (n < 0 || (size_t)n >= sizeof(path))
            break;
        if (ask(SOS_CALL_OPEN, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL, 0600, path, (size_t)n, &fd)) {
            ask(SOS_CALL_CLOSE, (uint32_t)fd, 0, path, 0, &e);
            lua_pushlstring(L, path, (size_t)n);
            return 1;
        }
        if (fd != SOS_EEXIST)
            return luaL_error(L, "unable to generate a unique filename: %s", script_error());
    }
    return luaL_error(L, "unable to generate a unique filename");
}
#endif

void lua_os_push(lua_State *L, const lua_os_ops_t *o) {
    static const luaL_Reg os[] = {
        {"clock", os_clock},     {"date", os_date},     {"difftime", os_difftime}, {"execute", os_execute},
        {"exit", os_exit},       {"getenv", os_getenv}, {"setlocale", os_setlocale}, {"time", os_time},
#if SOS_HAVE_FILES
        {"remove", os_remove},   {"rename", os_rename}, {"tmpname", os_tmpname},
#endif
        {NULL, NULL},
    };
    ops = o;
    luaL_newlib(L, os);
}
