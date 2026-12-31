// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The options before a script: see script_opts.h.

#include "script/script_opts.h"

#include <stdio.h>
#include <string.h>

#include "core/memlimit.h"

const char *script_opts_size(const char *s, uint32_t *bytes) {
    uint64_t n = 0;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (uint64_t)(*p - '0');
        if (n > MEMLIMIT_LUA_MAX)
            n = (uint64_t)MEMLIMIT_LUA_MAX + 1;     // too big already: no overflow later
        p++;
    }
    if (p == s)
        return "-m: not a size (a number with K or M after it: 512K, 2M)";
    if (*p == 'K' || *p == 'k')
        n *= 1024u, p++;
    else if (*p == 'M' || *p == 'm')
        n *= 1024u * 1024u, p++;
    if (*p)
        return "-m: not a size (a number with K or M after it: 512K, 2M)";
    if (n < MEMLIMIT_LUA_MIN || n > MEMLIMIT_LUA_MAX)
        return "-m: the size must be from 16K to 8M";
    *bytes = (uint32_t)n;
    return NULL;
}

const char *script_opts_take(int argc, char *const *argv, int *at, script_opts_t *o) {
    *o = (script_opts_t){0};
    bool have_m = false;
    while (*at < argc && argv[*at]) {
        const char *w = argv[*at];
        if (!strcmp(w, "-p") || !strcmp(w, "-s")) {
            bool *which = w[1] == 'p' ? &o->psram : &o->sram;
            if (*which)
                return w[1] == 'p' ? "-p given twice" : "-s given twice";
            *which = true;
            if (o->psram && o->sram)
                return "-p (PSRAM) and -s (SRAM) don't go together";
            (*at)++;
        } else if (!strcmp(w, "-f")) {
            if (o->fast)
                return "-f given twice";
            o->fast = true;
            (*at)++;
        } else if (!strcmp(w, "-m")) {
            if (have_m)
                return "-m given twice";
            if (*at + 1 >= argc || !argv[*at + 1])
                return "-m needs a size (16K to 8M)";
            const char *why = script_opts_size(argv[*at + 1], &o->limit);
            if (why)
                return why;
            have_m = true;
            *at += 2;
        } else {
            break;
        }
    }
    return NULL;
}

const char *script_opts_size_text(uint32_t bytes, char *out, unsigned cap) {
    if (bytes && bytes % (1024u * 1024u) == 0)
        snprintf(out, cap, "%lu MB", (unsigned long)(bytes / (1024u * 1024u)));
    else if (bytes && bytes % 1024u == 0)
        snprintf(out, cap, "%lu KB", (unsigned long)(bytes / 1024u));
    else
        snprintf(out, cap, "%lu bytes", (unsigned long)bytes);
    return out;
}

size_t script_args_pack(char *buf, int n, char *const *words) {
    size_t len = 0;
    for (int i = 0; i < n; i++) {
        size_t w = strlen(words[i]) + 1;
        if (buf)
            memcpy(buf + len, words[i], w);
        len += w;
    }
    return len;
}
