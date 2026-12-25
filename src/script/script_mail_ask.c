// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "script/script_mail_ask.h"

#include <stdlib.h>
#include <string.h>

static int by_uid(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

size_t script_mail_pack(uint8_t *out, size_t cap, uint32_t *uids, uint32_t n, const char *to,
                        uint32_t *count) {
    size_t name = strlen(to);
    *count = 0;
    if (!n || n > SCRIPT_MAIL_MOVE_MAX || !name || name > SCRIPT_MAIL_FOLDER_MAX)
        return 0;
    qsort(uids, n, sizeof(uids[0]), by_uid);
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!k || uids[i] != uids[k - 1])
            uids[k++] = uids[i];
    size_t list = k * sizeof(uids[0]);
    if (!uids[0] || list + name + 1 > cap)
        return 0;
    memcpy(out, uids, list);
    memcpy(out + list, to, name + 1);
    *count = k;
    return list + name + 1;
}

bool script_mail_unpack(script_mail_ask_t *ask, const uint8_t *data, size_t len, uint32_t count) {
    ask->n = 0;
    if (!count || count > SCRIPT_MAIL_MOVE_MAX)
        return false;
    size_t list = count * sizeof(ask->uids[0]);
    if (len < list + 2 || len - list > sizeof(ask->to))
        return false;
    size_t name = len - list - 1;
    memcpy(ask->uids, data, list);
    memcpy(ask->to, data + list, name + 1);
    if (ask->to[name] || strnlen(ask->to, name) != name || !ask->uids[0])
        return false;
    for (uint32_t i = 1; i < count; i++)
        if (ask->uids[i] <= ask->uids[i - 1])
            return false;
    ask->n = count;
    return true;
}
