// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.input: the Lua function around the question. See lua_input.h.

#include "lua/lua_input.h"

#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"

CORE1_STATIC_LUA static lua_input_ask_fn input_ask;

static int l_input(lua_State *L) {
    size_t n;
    const char *text = luaL_optlstring(L, 1, "", &n);
    luaL_argcheck(L, n <= SCRIPT_INPUT_PROMPT_MAX, 1, "prompt over 80 bytes");
    char prompt[SCRIPT_INPUT_PROMPT_MAX + 1];
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        prompt[i] = c < 0x20 || c == 0x7f ? '.' : (char)c;
    }
    prompt[n] = '\0';
    const char *line = NULL, *why = NULL;
    size_t len = 0;
    int r = input_ask(prompt, &line, &len, &why);
    if (r > 0) {
        lua_pushlstring(L, line, len);
        return 1;
    }
    lua_pushnil(L);
    if (r == 0)
        return 1;
    lua_pushstring(L, why ? why : "no answer");
    return 2;
}

void lua_input_push(lua_State *L, lua_input_ask_fn ask) {
    input_ask = ask;
    lua_pushcfunction(L, l_input);
}
