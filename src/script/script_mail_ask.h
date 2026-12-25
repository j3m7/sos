// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.mail.move's request as it goes from core 1 to core 0: the messages' UIDs, 4 bytes each in the
// chip's order, then the target folder's name ending in NUL. Pure C, for both cores.

#ifndef SOS_SCRIPT_MAIL_ASK_H
#define SOS_SCRIPT_MAIL_ASK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCRIPT_MAIL_MOVE_MAX   500      // messages in one request
#define SCRIPT_MAIL_FOLDER_MAX 255      // a folder's name (IMAP_TOKEN_MAX)
#define SCRIPT_MAIL_ASK_MAX    (SCRIPT_MAIL_MOVE_MAX * 4 + SCRIPT_MAIL_FOLDER_MAX + 1)

// Core 0's copy of the payload, checked: `uids` rising, none 0 and none twice.
typedef struct {
    uint32_t n;
    uint32_t uids[SCRIPT_MAIL_MOVE_MAX];
    char to[SCRIPT_MAIL_FOLDER_MAX + 1];
} script_mail_ask_t;

// The request into `out`; `uids` is sorted in place and a UID given twice kept once. The bytes used
// and in *count the UIDs, or 0 when there are none or too many, one is 0, the name is empty or too
// long, or it doesn't fit.
size_t script_mail_pack(uint8_t *out, size_t cap, uint32_t *uids, uint32_t n, const char *to,
                        uint32_t *count);
// The `len` bytes at `data` with `count` UIDs into *ask. Each byte is read once, as core 1 may be
// writing them, and only the copy is checked. False unless they are a whole request.
bool script_mail_unpack(script_mail_ask_t *ask, const uint8_t *data, size_t len, uint32_t count);

#endif
