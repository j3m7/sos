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
#include "script/script_opts.h"
#include "test.h"

#define DEFAULT_PATH "/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua"

#define W(s) ((char[]){s})              // a word as the shell hands it over: argv's type

static int handled;                 // times the message handler ran

static int handler(lua_State *L) {
    handled++;
    lua_pushfstring(L, "handled: %s", lua_tostring(L, 1));
    return 1;
}

// Run `code` as the script at `path` started with `n` words, as lua_core1.c's run_script() does:
// the message handler at stack index 1, the chunk at 2, then lua_script_call(). The result is the
// global `out` as a string, or "raised: <message>".
static char result[1024];
static const char *run_as(const char *path, const char *home, int n, char *const *words,
                          const char *code) {
    char packed[1024];
    size_t len = script_args_pack(NULL, n, words);
    CHECK(len <= sizeof(packed));
    CHECK(script_args_pack(packed, n, words) == len);

    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 3);
    lua_newtable(L);                            // package, as far as lua_script_path() looks
    lua_pushstring(L, DEFAULT_PATH);
    lua_setfield(L, -2, "path");
    lua_setglobal(L, LUA_LOADLIBNAME);

    handled = 0;
    lua_pushcfunction(L, handler);
    int r = luaL_loadstring(L, code);
    if (r == LUA_OK)
        r = lua_script_call(L, path, len ? packed : NULL, len, home, 1);
    if (r != LUA_OK) {
        CHECK(lua_gettop(L) == 2);              // the handler and the error
        snprintf(result, sizeof(result), "raised: %s", lua_tostring(L, -1));
    } else {
        CHECK(lua_gettop(L) == 1);              // the chunk and its words are gone
        lua_getglobal(L, "out");
        const char *out = lua_tostring(L, -1);
        snprintf(result, sizeof(result), "%s", out ? out : "(nil)");
    }
    lua_close(L);
    return result;
}

static const char *run_at(const char *path, int n, char *const *words, const char *code) {
    return run_as(path, NULL, n, words, code);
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
    CHECK(script_args_pack(NULL, 0, NULL) == 0);
    CHECK(script_args_pack(NULL, 4, words) == 9);
    CHECK(script_args_pack(buf, 4, words) == 9);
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

TEST(more_words_than_a_command_line_holds) {
    // 127 one-letter words (a 256-byte line holds 125 after `lua f`). All arrive, in order.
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

TEST(an_error_in_the_script_goes_through_the_handler) {
    // The script's own error: the handler at index 1 sees it, once, as run_script()'s traceback does.
    char *words[] = {W("one")};
    CHECK(!strcmp(run(1, words, "error('boom ' .. (...), 0)"), "raised: handled: boom one"));
    CHECK(handled == 1);
    // A script that returns values: dropped, the stack is left as it was.
    CHECK(!strcmp(run(1, words, "out = 'ran' return 1, 2, 3"), "ran"));
    CHECK(handled == 0);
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
    // SCRIPT_REQ_PATH_MAX is 256: a 255-byte path. The directory goes on whole; nothing is cut.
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

// A user's modules (docs/design/run-by-name.md §7): after the script's directory, before the
// card's own. The `home` is what core 0 gives: "/home/<name>" of a user whose home it is.
#define LIB(h) h "/lib/?.lua;" h "/lib/?/init.lua;"

TEST(a_users_lib_is_between_the_script_directory_and_the_shared_modules) {
    CHECK(!strcmp(run_as("/apps/plot/main.lua", "/home/alice", 0, NULL, "out = package.path"),
                  "/apps/plot/?.lua;/apps/plot/?/init.lua;" LIB("/home/alice") DEFAULT_PATH));
    // A script of the user's own, in their home's bin: its directory still first.
    CHECK(!strcmp(run_as("/home/alice/bin/x", "/home/alice", 0, NULL, "out = package.path"),
                  "/home/alice/bin/?.lua;/home/alice/bin/?/init.lua;" LIB("/home/alice")
                  DEFAULT_PATH));
    // The longest name: 16 characters.
    CHECK(!strcmp(run_as("/a/b", "/home/abcdefghijklmnop", 0, NULL, "out = package.path"),
                  "/a/?.lua;/a/?/init.lua;" LIB("/home/abcdefghijklmnop") DEFAULT_PATH));
}

TEST(no_home_leaves_the_path_as_it_was) {
    // Root's scripts and "nobody"'s: core 0 gives no home.
    CHECK(!strcmp(run_as("/apps/plot/main.lua", NULL, 0, NULL, "out = package.path"),
                  "/apps/plot/?.lua;/apps/plot/?/init.lua;" DEFAULT_PATH));
    CHECK(!strcmp(run_as("/apps/plot/main.lua", "", 0, NULL, "out = package.path"),
                  "/apps/plot/?.lua;/apps/plot/?/init.lua;" DEFAULT_PATH));
    // Not a home: not absolute, or "/" (what files_home_dir() says for none).
    CHECK(!strcmp(run_as("/a/b", "home/alice", 0, NULL, "out = package.path"),
                  "/a/?.lua;/a/?/init.lua;" DEFAULT_PATH));
    CHECK(!strcmp(run_as("/a/b", "/", 0, NULL, "out = package.path"),
                  "/a/?.lua;/a/?/init.lua;" DEFAULT_PATH));
}

TEST(a_home_a_template_cannot_name_is_left_out) {
    CHECK(!strcmp(run_as("/a/b", "/home/a?b", 0, NULL, "out = package.path"),
                  "/a/?.lua;/a/?/init.lua;" DEFAULT_PATH));
    CHECK(!strcmp(run_as("/a/b", "/home/a;b", 0, NULL, "out = package.path"),
                  "/a/?.lua;/a/?/init.lua;" DEFAULT_PATH));
}

TEST(the_users_lib_stays_when_the_script_directory_cannot_be_named) {
    CHECK(!strcmp(run_as("/what?/main.lua", "/home/alice", 0, NULL, "out = package.path"),
                  LIB("/home/alice") DEFAULT_PATH));
}

// `lua -e` and the prompt have no file: no directory, the user's lib alone.
static int lib_only(lua_State *L) {
    lua_script_path(L, NULL, "/home/alice");
    lua_getglobal(L, LUA_LOADLIBNAME);
    lua_getfield(L, -1, "path");
    return 1;
}

TEST(no_script_file_gets_only_the_users_lib) {
    lua_State *L = luaL_newstate();
    lua_newtable(L);
    lua_pushstring(L, DEFAULT_PATH);
    lua_setfield(L, -2, "path");
    lua_setglobal(L, LUA_LOADLIBNAME);
    lua_pushcfunction(L, lib_only);
    CHECK(lua_pcall(L, 0, 1, 0) == LUA_OK);
    CHECK(!strcmp(lua_tostring(L, -1), LIB("/home/alice") DEFAULT_PATH));
    lua_close(L);
}

TEST(an_empty_package_path_gets_no_trailing_separator) {
    lua_State *L = luaL_newstate();
    lua_newtable(L);
    lua_pushstring(L, "");
    lua_setfield(L, -2, "path");
    lua_setglobal(L, LUA_LOADLIBNAME);
    lua_pushcfunction(L, lib_only);
    CHECK(lua_pcall(L, 0, 1, 0) == LUA_OK);
    CHECK(!strcmp(lua_tostring(L, -1), "/home/alice/lib/?.lua;/home/alice/lib/?/init.lua"));
    lua_close(L);
}

// package.path that the state doesn't have as a string: nothing is added, nothing raised.
static int no_path(lua_State *L) {
    lua_script_path(L, "/apps/main.lua", "/home/alice");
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


// --- a first line "#!..." (lua_script_load(), docs/design/run-by-name.md §4) --------------------

// Load `text` as the file "/apps/x", run it, and give `out` or the error message.
static const char *load_run(const char *text, size_t len) {
    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    int r = lua_script_load(L, text, len, "@/apps/x");
    if (r == LUA_OK)
        r = lua_pcall(L, 0, 0, 0);
    if (r != LUA_OK) {
        snprintf(result, sizeof(result), "raised: %s", lua_tostring(L, -1));
    } else {
        lua_getglobal(L, "out");
        const char *out = lua_tostring(L, -1);
        snprintf(result, sizeof(result), "%s", out ? out : "(nil)");
    }
    CHECK(r != LUA_OK || lua_gettop(L) == 1);
    lua_close(L);
    return result;
}

#define LOAD(text) load_run((text), sizeof(text) - 1)

TEST(a_shebang_line_is_a_comment) {
    CHECK(!strcmp(LOAD("#!/sys/bin/lua\nout = 'ran'\n"), "ran"));
    CHECK(!strcmp(LOAD("#!/sys/bin/lua\r\nout = 'ran'\r\n"), "ran"));
    CHECK(!strcmp(LOAD("#!/sys/bin/lua"), "(nil)"));               // only the line: an empty script
    CHECK(!strcmp(LOAD("#!"), "(nil)"));
    CHECK(!strcmp(LOAD("#!/usr/bin/env lua\nout = 'ran'"), "ran"));    // the loader doesn't judge it
    CHECK(!strcmp(LOAD("#!\nout = 1"), "1"));
}

TEST(a_shebang_keeps_the_line_numbers) {
    // The error is on the third line of the file, with the line there or not.
    CHECK(!strcmp(LOAD("#!/sys/bin/lua\nlocal a = 1\nerror('boom')\n"),
                  "raised: /apps/x:3: boom"));
    CHECK(!strcmp(LOAD("-- comment\nlocal a = 1\nerror('boom')\n"), "raised: /apps/x:3: boom"));
    CHECK(!strcmp(LOAD("#!/sys/bin/lua\n\n\nerror('boom')\n"), "raised: /apps/x:4: boom"));
    // A syntax error too.
    CHECK(strstr(LOAD("#!/sys/bin/lua\nlocal a = 1\nlocal = \n"), "/apps/x:3:") != NULL);
}

TEST(only_a_shebang_is_skipped) {
    // "#[[" is not a comment: loading it is the error plain Lua gives, and it doesn't become
    // "--[[", a long comment that swallows the code.
    CHECK(strstr(LOAD("#[[\nout = 'ran'\n]]\n"), "raised:") != NULL);
    CHECK(strstr(LOAD("# a line\nout = 'ran'\n"), "raised:") != NULL);
    CHECK(strstr(LOAD("#\nout = 'ran'\n"), "raised:") != NULL);
    CHECK(!strcmp(LOAD("out = '#!'\n"), "#!"));                   // inside the text, nothing
    CHECK(!strcmp(LOAD(""), "(nil)"));
    CHECK(strstr(LOAD("#"), "raised:") != NULL);
}

TEST(a_shebang_text_may_not_be_a_precompiled_chunk) {
    // Text only, with or without the line: a binary chunk's signature is refused either way.
    CHECK(strstr(LOAD("\x1bLua"), "raised:") != NULL);
    CHECK(strstr(LOAD("#!/sys/bin/lua\n\x1bLua"), "raised:") != NULL);
}

TEST(a_long_script_with_a_shebang) {
    // The text is given whole after the first byte: nothing cut, whatever its length.
    enum { LINES = 10000 };
    char *text = malloc(64 + (size_t)LINES * 16);
    CHECK(text != NULL);
    size_t n = (size_t)snprintf(text, 64, "#!/sys/bin/lua\nout = 0\n");
    for (int i = 0; i < LINES; i++)
        n += (size_t)sprintf(text + n, "out = out + 1\n");
    CHECK(!strcmp(load_run(text, n), "10000"));
    free(text);
}

TEST_MAIN(
    RUN(packing);
    RUN(no_arguments);
    RUN(several_arguments);
    RUN(words_with_spaces_and_empty_words);
    RUN(more_words_than_a_command_line_holds);
    RUN(the_script_owns_arg);
    RUN(an_error_in_the_script_goes_through_the_handler);
    RUN(the_script_directory_is_first_on_the_path);
    RUN(a_directory_a_template_cannot_name_is_left_out);
    RUN(a_path_at_the_limit);
    RUN(no_package_path_to_add_to);
    RUN(a_users_lib_is_between_the_script_directory_and_the_shared_modules);
    RUN(no_home_leaves_the_path_as_it_was);
    RUN(a_home_a_template_cannot_name_is_left_out);
    RUN(the_users_lib_stays_when_the_script_directory_cannot_be_named);
    RUN(no_script_file_gets_only_the_users_lib);
    RUN(an_empty_package_path_gets_no_trailing_separator);
    RUN(a_shebang_line_is_a_comment);
    RUN(a_shebang_keeps_the_line_numbers);
    RUN(only_a_shebang_is_skipped);
    RUN(a_shebang_text_may_not_be_a_precompiled_chunk);
    RUN(a_long_script_with_a_shebang);
)
