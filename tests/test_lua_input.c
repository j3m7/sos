// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_input.c: sos.input's Lua side (#1138), with a real Lua state and a
// fake question that records the prompt it was given and answers with a line, the end of input
// or a refusal.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_input.h"
#include "test.h"

static char asked[256];             // the prompt the last question got
static int asks;                    // questions posed
static int answer_kind;             // what the fake answers: 1 a line, 0 the end, -1 no answer
static const char *answer_line;
static size_t answer_len;
static const char *answer_why;

static int fake_ask(const char *prompt, const char **line, size_t *len, const char **why) {
    asks++;
    snprintf(asked, sizeof(asked), "%s", prompt);
    CHECK(strlen(prompt) <= SCRIPT_INPUT_PROMPT_MAX);
    if (answer_kind > 0) {
        *line = answer_line;
        *len = answer_len;
    } else if (answer_kind < 0) {
        *why = answer_why;
    }
    return answer_kind;
}

static void answer_with(const char *line) {
    answer_kind = 1;
    answer_line = line;
    answer_len = strlen(line);
}

// Run `code` with `input` as sos.input does it. The result is the global `out` as a string, or
// "raised: <message>".
static char result[512];
static const char *run(const char *code) {
    asks = 0;
    asked[0] = '\0';
    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 2);
    lua_input_push(L, fake_ask);
    lua_setglobal(L, "input");
    if (luaL_dostring(L, code) != LUA_OK)
        snprintf(result, sizeof(result), "raised: %s", lua_tostring(L, -1));
    else {
        lua_getglobal(L, "out");
        const char *out = lua_tostring(L, -1);
        snprintf(result, sizeof(result), "%s", out ? out : "(nil)");
    }
    lua_close(L);
    return result;
}

// out = "<how many results>|<first>|<second>" of a call.
#define SHOW(call) "local function show(...) out = select('#', ...) .. '|' .. tostring((...)) .. "\
                   "'|' .. tostring((select(2, ...))) end show(" call ")"

TEST(a_line_comes_back_as_a_string) {
    answer_with("alpha beta");
    CHECK(!strcmp(run(SHOW("input('name? ')")), "1|alpha beta|nil"));
    CHECK(asks == 1 && !strcmp(asked, "name? "));
    // Always a string: a number is the script's to make.
    answer_with("42");
    CHECK(!strcmp(run("local v = input('n? ') out = type(v) .. ' ' .. (v + 1)"), "string 43"));
}

TEST(an_empty_line_is_not_the_end) {
    answer_with("");
    CHECK(!strcmp(run(SHOW("input('? ')")), "1||nil"));
    CHECK(!strcmp(run("out = type(input())"), "string"));
}

TEST(a_line_with_a_nul_in_it_keeps_its_length) {
    answer_kind = 1;
    answer_line = "a\0b";
    answer_len = 3;
    CHECK(!strcmp(run("out = #input()"), "3"));
}

TEST(the_end_of_input_is_nil_alone) {
    answer_kind = 0;                            // Ctrl-D on an empty line
    CHECK(!strcmp(run(SHOW("input('? ')")), "1|nil|nil"));
    // So a loop over answers ends there.
    CHECK(!strcmp(run("local n = 0 while input() do n = n + 1 end out = 'ended after ' .. n"),
                  "ended after 0"));
}

TEST(no_answer_is_nil_and_why) {
    answer_kind = -1;
    answer_why = "nobody to ask: the script runs in the background";
    CHECK(!strcmp(run(SHOW("input('? ')")),
                  "2|nil|nobody to ask: the script runs in the background"));
    answer_why = NULL;                          // (a question that gives no reason)
    CHECK(!strcmp(run(SHOW("input()")), "2|nil|no answer"));
}

TEST(the_prompt) {
    answer_with("x");
    run("input()");                             // none: an empty one
    CHECK(asks == 1 && !strcmp(asked, ""));
    run("input(7)");                            // a number, as any string argument takes one
    CHECK(!strcmp(asked, "7"));
    run("input('caf\xc3\xa9? ')");              // UTF-8 goes through as it is
    CHECK(!strcmp(asked, "caf\xc3\xa9? "));
    // Not a string: an argument error, and nothing is asked.
    CHECK(!strncmp(run("input({})"), "raised: ", 8) && strstr(result, "string expected"));
    CHECK(asks == 0);
    CHECK(!strncmp(run("input(true)"), "raised: ", 8) && asks == 0);
}

TEST(control_characters_in_the_prompt_show_as_dots) {
    // The shell redraws the prompt in place: a newline, a tab or an escape sequence in it would
    // put the cursor somewhere else.
    answer_with("x");
    run("input('two\\nlines\\t\\27[2J\\r\\127? ')");
    CHECK(asks == 1 && !strcmp(asked, "two.lines..[2J..? "));
    run("input('a\\0b')");                      // a NUL too: the prompt is not cut there
    CHECK(!strcmp(asked, "a.b"));
}

TEST(the_prompt_length_limit) {
    answer_with("x");
    char code[256];
    snprintf(code, sizeof(code), "out = input(string.rep('p', %d))", SCRIPT_INPUT_PROMPT_MAX);
    CHECK(!strcmp(run(code), "x") && asks == 1 && strlen(asked) == SCRIPT_INPUT_PROMPT_MAX);
    snprintf(code, sizeof(code), "out = input(string.rep('p', %d))", SCRIPT_INPUT_PROMPT_MAX + 1);
    CHECK(!strncmp(run(code), "raised: ", 8) && strstr(result, "prompt over 80 bytes"));
    CHECK(asks == 0);                           // refused before anything is asked
}

TEST_MAIN(
    RUN(a_line_comes_back_as_a_string);
    RUN(an_empty_line_is_not_the_end);
    RUN(a_line_with_a_nul_in_it_keeps_its_length);
    RUN(the_end_of_input_is_nil_alone);
    RUN(no_answer_is_nil_and_why);
    RUN(the_prompt);
    RUN(control_characters_in_the_prompt_show_as_dots);
    RUN(the_prompt_length_limit);
)
