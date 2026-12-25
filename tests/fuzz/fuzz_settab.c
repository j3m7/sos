// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/settab.c with the tables of all three settings records: any list of fields. On an open
// board whoever has the USB port writes one (provisioning), and older firmware reads newer lists.
//
// What is taken must be within its bounds, and come back the same from a save. What isn't taken
// must leave nothing.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/setrecords.h"
#include "fuzz.h"
#include "net/net_settings.h"

static void must(bool ok, const char *what) {
    if (ok)
        return;
    fprintf(stderr, "fuzz_settab: %s\n", what);
    abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const settab_t *const tables[] = {&settings_identity_table, &settings_system_table,
                                             &settings_network_table};
    static const size_t longest[] = {IDENTITY_LONGEST, SYSTEM_LONGEST, NETWORK_LONGEST};
    static union {
        settings_identity_t identity;
        sos_config_t system;
        settings_network_t network;
        uint8_t bytes[sizeof(sos_config_t)];
    } a, b;
    static uint8_t list[SETREC_MAX], more[SETREC_MAX];
    uint8_t how = fuzz_byte(&data, &size);
    unsigned which = how % 3;
    const settab_t *t = tables[which];
    bool sealed = !(how & 0x40);
    if (size > SETREC_MAX)
        size = SETREC_MAX;
    uint8_t *in = malloc(size ? size : 1);          // its own size, for the sanitizer
    if (!in)
        return 0;
    if (size)
        memcpy(in, data, size);
    uint16_t tag = 0;
    memset(&a, 0xa5, sizeof(a));
    settab_result_t r = settab_decode(t, in, size, sealed, &a, &tag);
    if (r != SETTAB_OK) {
        for (size_t i = 0; i < t->size; i++)
            must(a.bytes[i] == 0, "something left of a record that wasn't taken");
        free(in);
        return 0;
    }
    must(settab_check(t, &a, &tag) == SETTAB_OK, "taken, and out of bounds");
    size_t len, len2, bare;
    must(settab_encode(t, &a, sealed, more, sizeof(more), &bare), "too long");
    must(bare <= longest[which] + (sealed ? 0 : 4 + CONFIG_CONSOLE_PW_MAX),
         "longer than the longest");
    if (sealed) {
        memcpy(list, in, size);
        len = size;
        if (settab_replace(t, &a, list, sizeof(list), &len)) {
            must(settab_decode(t, list, len, true, &b, &tag) == SETTAB_OK, "saved, and not taken");
            must(!memcmp(&a, &b, t->size), "saved, and not the same");
            memcpy(more, list, sizeof(list));
            len2 = len;
            must(settab_replace(t, &b, more, sizeof(more), &len2) && len2 == len &&
                 !memcmp(list, more, sizeof(list)), "a second save differs");
        } else {
            for (size_t i = 0; i < sizeof(list); i++)
                must(list[i] == 0, "something left of a list that doesn't fit");
        }
    }
    free(in);
    return 0;
}
