// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.mail: the messages of a mail folder on the card, and messages moved to another folder, for
// the user the script runs as. Core 0 does both (script/script_mail.h); this is the Lua side:
//
//     for m in sos.mail.messages(account [, folder]) do ... end
//     sos.mail.move(account, folder, uidvalidity, uids, to) -> {moved=, gone=, passed=}, or nil, why
//
// Pure Lua C API: lua_core1.c gives it the two requests; the host test gives it script_mail.c over
// the mail commands' world (tests/test_script_mail.c).

#ifndef SOS_LUA_MAIL_H
#define SOS_LUA_MAIL_H

#include <stdint.h>

#include "lua.h"
#include "script/script_mail_ask.h"

// Each gives NULL and the answer's records (script_info.h) in *data, *len bytes, which stay there
// until the next request; or why not. They may raise (Ctrl-C). `path`: "<account>[/<folder>]",
// shorter than SCRIPT_REQ_PATH_MAX.
typedef struct {
    // The page after the UID `after` (0: the first) of the folder with this UIDVALIDITY (0: any).
    const char *(*page)(lua_State *L, const char *path, uint32_t uidvalidity, uint32_t after,
                        const uint8_t **data, uint32_t *len);
    // 1 to SCRIPT_MAIL_MOVE_MAX UIDs, none 0, which may be reordered; `to`: 1 to
    // SCRIPT_MAIL_FOLDER_MAX bytes.
    const char *(*move)(lua_State *L, const char *path, uint32_t uidvalidity, uint32_t *uids,
                        uint32_t n, const char *to, const uint8_t **data, uint32_t *len);
} lua_mail_ops_t;

// Push the table {messages=, move=}.
void lua_mail_push(lua_State *L, const lua_mail_ops_t *ops);

#endif
