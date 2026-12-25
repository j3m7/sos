// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua as core 0 sees it. See lua_lang.h.

#include "lua/lua_lang.h"

#include "core/core1_statics.h"
#include "lua.h"
#include "lua/lua_complete.h"
#include "lua/lua_core1.h"
#include "lua/lua_mem.h"
#include "script/script_host.h"

const script_lang_t lua_lang = {
    .name = "lua",
    .title = "Lua",
    .code_opt = "-e",
    .kind = &lua_kind,
    .statics = __core1_lua_start,
    .statics_end = __core1_lua_end,
    .limit = MEMLIMIT_LUA,
    .limit_psram = MEMLIMIT_LUA_PSRAM,
    .want = lua_mem_want,
    .admit = lua_mem_start_admit,
    .req_data = lua_mem_req_data,
    .out_buf = lua_mem_out_buf,
    .release = LUA_RELEASE,
    .name_chars = LUA_COMPLETE_CHARS,
};

void lua_command(shell_t *sh, int argc, char **argv) {
    script_host_command(sh, argc, argv, &lua_lang);
}
