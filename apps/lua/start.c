// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `lua` does on SOS before anything of a script or of the command line runs, in place of lua.c's luai_openlibs() (settings.h). It opens
// the libraries, as Lua as it comes does, and then sets three things:
// - the collector starts sooner;
// - `require` looks in the script's directory and in ~/lib too, as the firmware's Lua does (src/lua/lua_script.c);
// - what root runs is root's alone: the script and its modules are files that nobody else can change (src/files/untrusted.c has the rule).
// README.md has the reasons and the measurements.

#include <errno.h>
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

static const char the_file[] = "isn't root's, or group or others can write it";
static const char no_card[] = "is on a card that isn't adopted, or root has no /root";
static const char unseen[] = "can't be looked at";

// How someone other than root can put another file in the place of this one, by a directory above it; NULL: nobody can. Cuts the path.
static const char *others_change_above(char *path) {
    struct stat st;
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

// How someone other than root can change the file, or put another in its place; NULL: nobody can. Once all of it is root's alone only root can
// change that before the file is opened; for the script that is after all of LUA_INIT, -e and -l. SOS follows no links. Two exceptions:
// - who has the file open for writing from before a chmod. Until that is closed SOS opens it for nobody else;
// - another card that is put in between. $HOME stays what it was at the start, so it doesn't say whether that card is adopted.
static const char *others_change(const char *file) {
    char path[PATH_MAX];
    struct stat st;
    // On a card that isn't adopted an owner says nothing. SOS tells a program only this of it: root has no $HOME there (files_home_dir()).
    if (!getenv("HOME"))
        return no_card;
    if (!realpath(file, path) || stat(path, &st))
        return unseen;
    if (st.st_uid || (st.st_mode & 022))
        return the_file;
    return others_change_above(path);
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

// The script's file that the command line names, or NULL. "-" is what is piped in, but for `lua -- -`: lua.c's handle_script().
static const char *script_file(char **argv, int script) {
    return script > 0 && (strcmp(argv[script], "-") || !strcmp(argv[script - 1], "--")) ? argv[script] : NULL;
}

// The script that root starts, by the rule for its modules, before -e and -l run anything. The firmware's Lua refuses one in root's schedule
// and warns about one that is typed; which of the two it is, a program can't tell, so it refuses both.
static void check_script(lua_State *L, const char *file) {
    struct stat st;
    if (stat(file, &st))                // at once, in Lua's words: nobody puts one there while -e runs
        luaL_error(L, "cannot open %s: %s", file, strerror(errno));
    if (S_ISDIR(st.st_mode))            // no script: and nobody is told to change whose /tmp is
        luaL_error(L, "cannot open %s: %s", file, strerror(EISDIR));
    const char *why = others_change(file);
    if (!why)
        return;
    char path[PATH_MAX];
    const char *first = ". First copy it to /root";     // a directory is the reason, or one more. A new file there is root's, and only root can write it
    if (why == no_card || why == unseen)
        first = "";
    else if (why == the_file && realpath(file, path) && !others_change_above(path))
        first = ". First 'chown root' and 'chmod go-w' it";
    luaL_error(L, "cannot read '%s': it %s: root's lua doesn't run it%s", file, why, first);        // as root's make says it
}

void sos_lua_open(lua_State *L, char **argv, int script) {
    const char *file = script_file(argv, script);
    luaL_openlibs(L);
    if (file && may_be_root())
        check_script(L, file);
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
    // The script's own directory goes first.
    char path[PATH_MAX];
    if (file && realpath(file, path)) {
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
