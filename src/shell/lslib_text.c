// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/lslib_text.h"

#include <stdio.h>
#include <string.h>

#include "shell/termtext.h"

#define PATH_SHOWN 95

static void size_text(uint32_t bytes, char *to, size_t cap) {
    uint32_t kb = (bytes + 1023) / 1024;
    if (kb < 1000)
        snprintf(to, cap, "%lu KB", (unsigned long)kb);
    else
        snprintf(to, cap, "%lu.%lu MB", (unsigned long)(kb / 1024), (unsigned long)(kb % 1024 * 10 / 1024));
}

// What lies here is for everyone, and its path no secret. By the path alone: no line needs the card for it.
static bool of_the_system(const char *path) {
    static const char *const places[] = { "/var/bin/", "/var/lib/", "/var/apps/", "/lib/" };
    for (unsigned i = 0; i < sizeof places / sizeof *places; i++)
        if (!strncmp(path, places[i], strlen(places[i])))
            return true;
    return false;
}

// A name may hold any byte: a newline in it would look like another row.
static const char *shown(const char *path, bool whole, char to[PATH_SHOWN + 1]) {
    const char *name = strrchr(path, '/');
    termtext_line(to, PATH_SHOWN, whole || !name || of_the_system(path) ? path : name + 1);
    return to;
}

static bool ask_who(const lslib_ask_t *ask, uint32_t id, lslib_who_t *w) {
    *w = (lslib_who_t){ .user = "?", .path = "" };
    return ask->who(ask->arg, id, w);
}

static void users(const lslib_ask_t *ask, const part_t *p) {
    char line[LSLIB_LINE], path[PATH_SHOWN + 1];
    lslib_who_t w;
    int width = 0;
    for (const part_ref_t *r = NULL; (r = parts_user(p, r));)
        if (ask_who(ask, r->id, &w) && (int)strlen(w.user) > width)
            width = (int)strlen(w.user);
    for (const part_ref_t *r = NULL; (r = parts_user(p, r));) {
        ask_who(ask, r->id, &w);
        // Its own code: the file's line has said what it is. The program's path may be cut.
        bool own = w.path[0] && !strncmp(w.path, p->file->path, strlen(w.path));
        if (own || !w.path[0])
            snprintf(line, sizeof line, "%24s%lu %.40s", "", (unsigned long)r->id, w.user);
        else
            snprintf(line, sizeof line, "%24s%lu %-*.40s %s", "", (unsigned long)r->id, width, w.user, shown(w.path, w.mine, path));
        ask->line(ask->arg, line);
    }
}

void lslib_text(const lslib_ask_t *ask) {
    static const char *const now[] = { [LSLIB_SAME] = "", [LSLIB_REPLACED] = " (old: the file was replaced)",
                                       [LSLIB_GONE] = " (old: the file is gone)", [LSLIB_UNKNOWN] = "" };
    char line[LSLIB_LINE], size[16], hash[9], path[PATH_SHOWN + 1];
    const part_t *p;
    uint32_t sum = 0;
    unsigned n = 0;
    if (!parts_at(0)) {
        ask->line(ask->arg, "nothing is shared");
        return;
    }
    ask->line(ask->arg, "  SIZE  HASH      USED  FILE");
    for (; (p = parts_at(n)); n++) {
        lslib_who_t w;
        bool mine = false;
        unsigned used = parts_users(p); // first: the list is right, and has an end
        for (const part_ref_t *r = NULL; (r = parts_user(p, r));)
            mine |= ask_who(ask, r->id, &w) && w.mine;
        size_text(p->bytes, size, sizeof size);
        snprintf(hash, sizeof hash, "%02x%02x%02x%02x", p->hash[0], p->hash[1], p->hash[2], p->hash[3]);
        snprintf(line, sizeof line, "%6s  %-8s  %4u  %s%s", size, p->ready ? hash : "-", used,
                 shown(p->file->path, mine, path), p->ready ? now[ask->file(ask->arg, p->file)] : " (being loaded)");
        ask->line(ask->arg, line);
        users(ask, p);
        sum += p->bytes;
    }
    size_text(sum, size, sizeof size);
    snprintf(line, sizeof line, "%u shared, %s", n, size);
    ask->line(ask->arg, line);
}
