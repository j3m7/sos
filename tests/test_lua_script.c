// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_script.c: the words after a script's name, packed on core 0's side
// and given to the script as `arg` and `...` (#1135), and the script's directory put first on
// package.path (#1141), with a real Lua state.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_script.h"
#include "test.h"

#define DEFAULT_PATH "/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua"

#define W(s) ((char[]){s})              // a word as the shell hands it over: argv's type

static const char *job_path;
static const char *job_args;
static size_t job_args_len;

// As lua_core1.c's l_script_env(): the path, then the words.
static int script_env(lua_State *L) {
    lua_script_path(L, job_path);
    return lua_script_args(L, job_path, job_args, job_args_len);
}

// Run `code` as the script at `path` started with `n` words: its chunk gets them as `...`, as
// lua_core1.c's run_script() passes them. The result is the global `out` as a string, or
// "raised: <message>".
static char result[1024];
static const char *run_at(const char *path, int n, char *const *words, const char *code) {
    char packed[1024];
    size_t len = lua_script_pack(NULL, n, words);
    CHECK(len <= sizeof(packed));
    CHECK(lua_script_pack(packed, n, words) == len);
    job_path = path;
    job_args = len ? packed : NULL;
    job_args_len = len;

    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 3);
    lua_newtable(L);                            // package, as far as lua_script_path() looks
    lua_pushstring(L, DEFAULT_PATH);
    lua_setfield(L, -2, "path");
    lua_setglobal(L, LUA_LOADLIBNAME);

    int r = luaL_loadstring(L, code);
    int nargs = 0;
    if (r == LUA_OK) {
        lua_pushcfunction(L, script_env);
        r = lua_pcall(L, 0, LUA_MULTRET, 0);
        if (r == LUA_OK)
            nargs = lua_gettop(L) - 1;
    }
    if (r == LUA_OK)
        r = lua_pcall(L, nargs, 0, 0);
    if (r != LUA_OK)
        snprintf(result, sizeof(result), "raised: %s", lua_tostring(L, -1));
    else {
        CHECK(lua_gettop(L) == 0);
        lua_getglobal(L, "out");
        const char *out = lua_tostring(L, -1);
        snprintf(result, sizeof(result), "%s", out ? out : "(nil)");
    }
    lua_close(L);
    return result;
}

static const char *run(int n, char *const *words, const char *code) {
    return run_at("/apps/plot/main.lua", n, words, code);
}

// arg as "[0]|[1]|...|#arg", then the chunk's `...` the same way.
#define SHOW                                                                                    \
    "local t = {arg[0]} for i = 1, #arg do t[#t + 1] = arg[i] end t[#t + 1] = #arg "            \
    "local v = {...} v[#v + 1] = select('#', ...) "                                            \
    "out = table.concat(t, '|') .. ' / ' .. table.concat(v, '|')"

TEST(packing) {
    char *words[] = {W("a"), W("b c"), W(""), W("d")};
    char buf[16];
    memset(buf, 'x', sizeof(buf));
    CHECK(lua_script_pack(NULL, 0, NULL) == 0);
    CHECK(lua_script_pack(NULL, 4, words) == 9);
    CHECK(lua_script_pack(buf, 4, words) == 9);
    CHECK(!memcmp(buf, "a\0b c\0\0d\0x", 10));  // each word with its NUL, nothing after
}

TEST(no_arguments) {
    // arg has only the script's path, and `...` is empty.
    CHECK(!strcmp(run(0, NULL, SHOW), "/apps/plot/main.lua|0 / 0"));
    CHECK(!strcmp(run(0, NULL, "out = type(arg) .. ' ' .. tostring(arg[1]) .. tostring(arg[-1])"),
                  "table nilnil"));
}

TEST(several_arguments) {
    char *words[] = {W("/var/log/a.csv"), W("10")};
    CHECK(!strcmp(run(2, words, SHOW), "/apps/plot/main.lua|/var/log/a.csv|10|2 / /var/log/a.csv|10|2"));
    // Always strings: a number is the script's to make.
    CHECK(!strcmp(run(2, words, "out = type(arg[2]) .. ' ' .. type((...))"),
                  "string string"));
    CHECK(!strcmp(run(2, words, "local file, n = ... out = file .. ':' .. (n + 1)"),
                  "/var/log/a.csv:11"));
}

TEST(words_with_spaces_and_empty_words) {
    // What the shell's quoting made of `lua main.lua "b c" "" -x 'it''s'`: kept as they are.
    char *words[] = {W("b c"), W(""), W("-x"), W("it's")};
    CHECK(!strcmp(run(4, words, SHOW), "/apps/plot/main.lua|b c||-x|it's|4 / b c||-x|it's|4"));
}

TEST(a_full_command_line_of_words) {
    // 127 one-letter words: what fits a 256-byte line after `lua f`. All arrive, in order.
    char letters[127][2];
    char *words[127];
    for (int i = 0; i < 127; i++) {
        letters[i][0] = (char)('a' + i % 26);
        letters[i][1] = '\0';
        words[i] = letters[i];
    }
    CHECK(!strcmp(run(127, words,
                      "local n = select('#', ...) local last = select(n, ...) "
                      "out = #arg .. ' ' .. n .. ' ' .. arg[1] .. arg[27] .. arg[127] .. last"),
                  "127 127 aaww"));
}

TEST(the_script_owns_arg) {
    // An ordinary global: the script may replace it, and `...` is unchanged by that.
    char *words[] = {W("one")};
    CHECK(!strcmp(run(1, words, "arg = nil out = tostring(arg) .. (...)"), "nilone"));
}

TEST(the_script_directory_is_first_on_the_path) {
    CHECK(!strcmp(run(0, NULL, "out = package.path"),
                  "/apps/plot/?.lua;/apps/plot/?/init.lua;" DEFAULT_PATH));
    // A script in "/": no double slash.
    CHECK(!strcmp(run_at("/main.lua", 0, NULL, "out = package.path"),
                  "/?.lua;/?/init.lua;" DEFAULT_PATH));
    // A space in the directory's name is fine.
    CHECK(!strcmp(run_at("/my apps/a/main.lua", 0, NULL, "out = package.path"),
                  "/my apps/a/?.lua;/my apps/a/?/init.lua;" DEFAULT_PATH));
}

TEST(a_directory_a_template_cannot_name_is_left_out) {
    // '?' stands for the module's name and ';' ends a template: neither can be written in one.
    CHECK(!strcmp(run_at("/what?/main.lua", 0, NULL, "out = package.path"), DEFAULT_PATH));
    CHECK(!strcmp(run_at("/a;b/c/main.lua", 0, NULL, "out = package.path"), DEFAULT_PATH));
    // In the file's own name they don't matter: only the directory goes on the path.
    CHECK(!strcmp(run_at("/apps/what?.lua", 0, NULL, "out = package.path"),
                  "/apps/?.lua;/apps/?/init.lua;" DEFAULT_PATH));
}

TEST(a_path_at_the_limit) {
    // LUA_PATH_MAX is 256: a 255-byte path. The directory goes on whole; nothing is cut.
    char path[256], want[1024];
    memset(path, 'd', sizeof(path));
    path[0] = '/';
    memcpy(path + 246, "/main.lua", 10);        // 246 + 9 = 255 bytes and the NUL
    CHECK(strlen(path) == 255);
    char dir[256];
    snprintf(dir, sizeof(dir), "%.246s", path);
    snprintf(want, sizeof(want), "%s/?.lua;%s/?/init.lua;" DEFAULT_PATH, dir, dir);
    CHECK(!strcmp(run_at(path, 0, NULL, "out = package.path"), want));
}

// package.path that the state doesn't have as a string: nothing is added, nothing raised.
static int no_path(lua_State *L) {
    lua_script_path(L, "/apps/main.lua");
    return 0;
}

TEST(no_package_path_to_add_to) {
    lua_State *L = luaL_newstate();
    lua_pushcfunction(L, no_path);              // no `package` at all
    CHECK(lua_pcall(L, 0, 0, 0) == LUA_OK && lua_gettop(L) == 0);
    lua_newtable(L);
    lua_pushinteger(L, 7);
    lua_setfield(L, -2, "path");
    lua_setglobal(L, LUA_LOADLIBNAME);
    lua_pushcfunction(L, no_path);              // a `package.path` that isn't a string
    CHECK(lua_pcall(L, 0, 0, 0) == LUA_OK && lua_gettop(L) == 0);
    lua_getglobal(L, LUA_LOADLIBNAME);
    lua_getfield(L, -1, "path");
    CHECK(lua_isinteger(L, -1) && lua_tointeger(L, -1) == 7);
    lua_close(L);
}

TEST_MAIN(
    RUN(packing);
    RUN(no_arguments);
    RUN(several_arguments);
    RUN(words_with_spaces_and_empty_words);
    RUN(a_full_command_line_of_words);
    RUN(the_script_owns_arg);
    RUN(the_script_directory_is_first_on_the_path);
    RUN(a_directory_a_template_cannot_name_is_left_out);
    RUN(a_path_at_the_limit);
    RUN(no_package_path_to_add_to);
)
