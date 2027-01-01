// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/progmem_text.h"

#include <stdio.h>
#include <string.h>

#include "core/sensors.h"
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
    static const char *const places[] = { "/var/bin/", "/var/lib/", "/var/apps/" };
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

static bool ask_who(const progmem_ask_t *ask, uint32_t id, progmem_who_t *w) {
    *w = (progmem_who_t){ .user = "?", .path = "" };
    return ask->who(ask->arg, id, w);
}

static void users(const progmem_ask_t *ask, const part_t *p) {
    char line[PROGMEM_LINE], path[PATH_SHOWN + 1];
    progmem_who_t w;
    int width = 0;
    for (const part_ref_t *r = NULL; (r = parts_user(p, r));)
        if (ask_who(ask, r->id, &w) && (int)strlen(w.user) > width)
            width = (int)strlen(w.user);
    for (const part_ref_t *r = NULL; (r = parts_user(p, r));) {
        if (r->id == PROGMEM_WRITER) {
            snprintf(line, sizeof line, "%24sbeing copied to flash", "");
            ask->line(ask->arg, line);
            continue;
        }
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

void progmem_text(const progmem_ask_t *ask) {
    static const char *const now[] = { [PROGMEM_SAME] = "", [PROGMEM_REPLACED] = " (old: the file was replaced)",
                                       [PROGMEM_GONE] = " (old: the file is gone)", [PROGMEM_UNKNOWN] = "" };
    char line[PROGMEM_LINE], size[16], hash[9], path[PATH_SHOWN + 1];
    const part_t *p;
    uint32_t sum = 0;
    unsigned n = 0;
    if (!parts_at(0)) {
        ask->line(ask->arg, "nothing is shared");
        return;
    }
    ask->line(ask->arg, "  SIZE  HASH      USED  FILE");
    for (; (p = parts_at(n)); n++) {
        progmem_who_t w;
        bool mine = false;
        unsigned used = parts_users(p); // first: the list is right, and has an end
        for (const part_ref_t *r = NULL; (r = parts_user(p, r));)
            if (r->id == PROGMEM_WRITER)
                used--;
            else
                mine |= ask_who(ask, r->id, &w) && w.mine;
        size_text(p->bytes, size, sizeof size);
        snprintf(hash, sizeof hash, "%02x%02x%02x%02x", p->hash[0], p->hash[1], p->hash[2], p->hash[3]);
        snprintf(line, sizeof line, "%6s  %-8s  %4u  %s%s%s", size, p->ready ? hash : "-", used,
                 shown(p->file->path, mine, path), ask->in_flash && ask->in_flash(p) ? " (in flash)" : "",
                 p->ready ? now[ask->file(ask->arg, p->file)] : " (being loaded)");
        ask->line(ask->arg, line);
        users(ask, p);
        sum += p->bytes;
    }
    size_text(sum, size, sizeof size);
    snprintf(line, sizeof line, "%u shared, %s", n, size);
    ask->line(ask->arg, line);
}

void progmem_copy(const codearea_copy_t *c, const char *name, char line[PROGMEM_LINE]) {
    static const char *const state[] = { [CODEAREA_FREE] = "", [CODEAREA_GOOD] = "", [CODEAREA_DAMAGED] = " (damaged: it will be erased)",
                                         [CODEAREA_LEAVING] = " (erased when no program uses it)", [CODEAREA_STUCK] = " (can't be erased)" };
    char size[16], path[PATH_SHOWN + 1];
    size_text(c->units * CODEAREA_UNIT, size, sizeof size);
    termtext_line(path, PATH_SHOWN, *name ? name : "?");
    snprintf(line, PROGMEM_LINE, "%6s  %02x%02x%02x%02x  %4s  %s%s", size, c->hash[0], c->hash[1], c->hash[2], c->hash[3], c->users ? "yes" : "no",
             path, state[c->state]);
}

void progmem_copies_sum(unsigned n, uint32_t bytes, char line[PROGMEM_LINE]) {
    char size[16], of[16];
    size_text(bytes, size, sizeof size);
    size_text(CODEAREA_BYTES, of, sizeof of);
    snprintf(line, PROGMEM_LINE, "%u in flash, %s of %s", n, size, of);
}

void progmem_use(const codeuse_line_t *l, bool lost, const codearea_copy_t *c, unsigned goes, const char *name, uint32_t now_s,
                 char line[PROGMEM_LINE]) {
    char starts[12] = "0", flash[12] = "0", last[24] = "-", place[12] = "-", size[16], path[PATH_SHOWN + 1];
    line[0] = '\0';
    if (!l && !c)
        return;                         // never: there is one of them
    if (l) {
        snprintf(starts, sizeof starts, "%lu", (unsigned long)l->starts);
        snprintf(flash, sizeof flash, "%lu", (unsigned long)l->flash);
        if (l->running)
            strcpy(last, "now");
        else
            sensors_format_age(last, sizeof last, now_s > l->last_s ? now_s - l->last_s : 0);
    } else if (lost) {
        starts[0] = flash[0] = last[0] = '?';
    }
    if (c && goes)
        snprintf(place, sizeof place, "%u", goes);
    const uint8_t *key = c ? c->hash : l->key;
    size_text(c ? c->units * CODEAREA_UNIT : l->bytes, size, sizeof size);
    termtext_line(path, PATH_SHOWN, *name ? name : "?");
    snprintf(line, PROGMEM_LINE, "%6s %6s %11s %5s %7s  %02x%02x%02x%02x  %s", starts, flash, last, place, size, key[0], key[1], key[2], key[3], path);
}
