// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `lua` does on SOS before anything of a script or of the command line runs, in place of lua.c's luai_openlibs() (settings.h). It opens
// the libraries, as Lua as it comes does, and then sets three things:
// - the collector starts sooner;
// - `require` looks in the script's directory and in ~/lib too, as the firmware's Lua does (src/lua/lua_script.c);
// - for root it loads only modules that nobody else can change, as there (src/files/untrusted.c).
// README.md has the reasons and the measurements.

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "lua.h"

#include "lauxlib.h"
#include "lualib.h"

// Nothing says directly who runs a program. SOS sets $USER, and nobody else can: "root" for root, "nobody" where a shell has no user's name.
// So whoever isn't somebody else by name counts as root.
static int may_be_root(void) {
    const char *user = getenv("USER");
    return !user || !*user || !strcmp(user, "root") || !strcmp(user, "nobody");
}

// How someone other than root can change the file, or put another in its place; NULL: nobody can. Once all of it is root's alone it stays
// so until the file is opened. SOS follows no links.
static const char *others_change(const char *file) {
    char path[PATH_MAX];
    struct stat st;
    // On a card that isn't adopted an owner says nothing. SOS tells a program only this of it: root has no $HOME there (files_home_dir()).
    if (!getenv("HOME"))
        return "is on a card that isn't adopted, or root has no /root";
    if (!realpath(file, path) || stat(path, &st))
        return "can't be looked at";
    if (st.st_uid || (st.st_mode & 022))
        return "isn't root's, or group or others can write it";
    const char *why = "is in a directory that isn't root's alone";
    for (char *slash; (slash = strrchr(path, '/')) && path[1]; why = "is below a directory that isn't root's alone") {
        slash[slash == path] = '\0';
        if (stat(path, &st))
            return "is below a directory that can't be looked at";
        if (st.st_uid || ((st.st_mode & 022) && !(st.st_mode & S_ISVTX)))       // sticky, as /tmp: what is root's there stays
            return why;
    }
    return NULL;
}

// package.searchers[2] for root, in place of Lua's own, which would open the file by its name again. Upvalues: package, package.searchpath.
static int root_searcher(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    lua_pushvalue(L, lua_upvalueindex(2));
    lua_pushvalue(L, 1);
    if (lua_getfield(L, lua_upvalueindex(1), "path") != LUA_TSTRING)
        return luaL_error(L, "'package.path' must be a string");
    lua_call(L, 2, 2);
    const char *file = lua_tostring(L, -2);
    if (!file)
        return 1;                       // where it looked
    const char *why = others_change(file);
    if (why)
        return luaL_error(L, "cannot read '%s': it %s: root's scripts don't load it", file, why);
    if (luaL_loadfile(L, file) != LUA_OK)
        return luaL_error(L, "error loading module '%s' from file '%s':\n\t%s", name, file, lua_tostring(L, -1));
    lua_pushstring(L, file);
    return 2;
}

// <dir>/?.lua;<dir>/?/init.lua; in front of the path, the string on the top. Not for a directory that a template can't name.
static void look_in(lua_State *L, const char *dir) {
    if (strpbrk(dir, "?;"))
        return;
    lua_pushfstring(L, "%s/?.lua;%s/?/init.lua;", dir, dir);
    lua_insert(L, -2);
    lua_concat(L, 2);
}

void sos_lua_open(lua_State *L, char **argv, int script) {
    luaL_openlibs(L);
    lua_gc(L, LUA_GCPARAM, LUA_GCPPAUSE, 120);      // of 250. It holds in both of the collector's modes

    lua_getglobal(L, LUA_LOADLIBNAME);
    lua_getfield(L, -1, "path");
    const char *home = getenv("HOME");
    if (home && home[0] == '/' && home[1]) {
        lua_pushfstring(L, "%s/lib", home);
        lua_insert(L, -2);
        look_in(L, lua_tostring(L, -2));
        lua_remove(L, -2);
    }
    // The script's own directory goes first. "-" is what is piped in, but for `lua -- -`: lua.c's handle_script().
    char path[PATH_MAX];
    if (script > 0 && (strcmp(argv[script], "-") || !strcmp(argv[script - 1], "--")) && realpath(argv[script], path)) {
        *strrchr(path, '/') = '\0';
        look_in(L, path);
    }
    lua_setfield(L, -2, "path");

    if (may_be_root()) {
        lua_getfield(L, -1, "searchers");
        lua_pushvalue(L, -2);
        lua_getfield(L, -1, "searchpath");
        lua_pushcclosure(L, root_searcher, 2);
        lua_rawseti(L, -2, 2);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}
