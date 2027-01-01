// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/codeuse.h"

#include <string.h>

#include "core/utf8cut.h"

_Static_assert(CODEUSE_LINES <= 255, "a byte for each in an order");

static codeuse_line_t *find(codeuse_t *u, const uint8_t *key) {
    for (codeuse_line_t *l = u->line; l < u->line + CODEUSE_LINES; l++)
        if (l->starts && !memcmp(l->key, key, sizeof l->key))
            return l;
    return NULL;
}

const codeuse_line_t *codeuse_find(const codeuse_t *u, const uint8_t *key) {
    return find((codeuse_t *)(uintptr_t)u, key);
}

// A free line, or the one that goes. NULL: all of them run.
static codeuse_line_t *room(codeuse_t *u) {
    codeuse_line_t *old = NULL;
    for (codeuse_line_t *l = u->line; l < u->line + CODEUSE_LINES; l++) {
        if (!l->starts)
            return l;
        if (!l->running && (!old || l->stamp < old->stamp))
            old = l;
    }
    u->lost = true;
    return old;
}

void codeuse_start(codeuse_t *u, const uint8_t *key, const char *path, uint32_t bytes, bool from_flash, uint32_t now_s) {
    codeuse_line_t *l = find(u, key);
    if (!l) {
        l = room(u);
        if (!l)
            return;
        *l = (codeuse_line_t){ .bytes = bytes };
        memcpy(l->key, key, sizeof l->key);
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : path;
        memcpy(l->name, name, utf8_cut(name, strlen(name), CODEUSE_NAME));
    }
    l->starts++;
    l->flash += from_flash;
    l->running++;
    l->stamp = ++u->stamp;
    l->last_s = now_s;
}

void codeuse_end(codeuse_t *u, const uint8_t *key, uint32_t now_s) {
    codeuse_line_t *l = find(u, key);
    if (!l || !l->running)
        return;
    l->running--;
    l->stamp = ++u->stamp;
    l->last_s = now_s;
}

static bool before(const codeuse_line_t *a, const codeuse_line_t *b) {
    return !a->running != !b->running ? a->running != 0 : a->stamp > b->stamp;
}

unsigned codeuse_order(const codeuse_t *u, uint8_t order[CODEUSE_LINES]) {
    unsigned n = 0;
    for (unsigned i = 0; i < CODEUSE_LINES; i++) {
        if (!u->line[i].starts)
            continue;
        unsigned k = n++;
        for (; k && before(&u->line[i], &u->line[order[k - 1]]); k--)
            order[k] = order[k - 1];
        order[k] = (uint8_t)i;
    }
    return n;
}
