// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file or directory a script is reading, held open between requests (see lua_held.h).

#include "lua/lua_held.h"

#include <string.h>

#include "files/holds.h"

// The handle is open: hold the files layer until it closes (#849).
static void opened(lua_held_t *h) {
    h->open = true;
    h->hold = files_hold();
}

// Close the open file or directory, if any, and give its hold back (once: `open` goes false).
static void close_open(lua_held_t *h) {
    if (!h->open)
        return;
    if (h->kind == LUA_HELD_FILE)
        f_close(&h->f);
    else if (h->kind == LUA_HELD_DIR)
        f_closedir(&h->d);
    h->open = false;
    files_release(h->hold);
}

void lua_held_release(lua_held_t *h) {
    close_open(h);
    h->ended = false;
    h->has_carry = false;
    h->kind = LUA_HELD_NONE;
    h->path[0] = '\0';
    h->pos = 0;
}

void lua_held_idle(lua_held_t *h, uint64_t now_us) {
    if (!h->open || now_us - h->used_us < LUA_HELD_IDLE_US)
        return;
    close_open(h);
    h->has_carry = false;               // a directory reopened skips to `pos`, this entry next
}

// Is `path` held as `kind`, on `card`? A held path on another card is let go: LUA_HELD_CARD_CHANGED.
static FRESULT same(lua_held_t *h, lua_held_kind_t kind, const char *path, uint32_t card,
                    bool *held) {
    *held = h->kind == kind && !strcmp(h->path, path);
    if (*held && h->card != card) {
        lua_held_release(h);
        *held = false;
        return LUA_HELD_CARD_CHANGED;
    }
    if (!*held)
        lua_held_release(h);
    return FR_OK;
}

static void take(lua_held_t *h, lua_held_kind_t kind, const char *path, uint32_t card) {
    h->kind = kind;
    h->card = card;
    h->ended = false;
    h->pos = 0;
    h->has_carry = false;
    strncpy(h->path, path, sizeof(h->path) - 1);
    h->path[sizeof(h->path) - 1] = '\0';
}

FRESULT lua_held_read(lua_held_t *h, const char *path, uint64_t offset, uint32_t card,
                      uint64_t now_us, void *buf, UINT cap, UINT *got) {
    uint32_t id;
    return lua_held_read_id(h, path, offset, card, now_us, 0, buf, cap, got, &id);
}

FRESULT lua_held_read_id(lua_held_t *h, const char *path, uint64_t offset, uint32_t card,
                         uint64_t now_us, uint32_t expect, void *buf, UINT cap, UINT *got,
                         uint32_t *id) {
    *got = 0;
    *id = 0;
    bool held;
    FRESULT fr = same(h, LUA_HELD_FILE, path, card, &held);
    if (fr != FR_OK)
        return fr;
    h->used_us = now_us;
    if (held && h->ended && offset == h->pos) {
        *id = h->id;                            // the end, already reached: nothing more
        return expect && h->id != expect ? LUA_HELD_FILE_CHANGED : FR_OK;
    }
    if (!held || !h->open) {                    // new, or closed (its end, or idle): open
        lua_held_release(h);
        take(h, LUA_HELD_FILE, path, card);
        h->used_us = now_us;
        h->opens++;
        fr = f_open(&h->f, path, FA_READ);
        if (fr != FR_OK) {
            h->kind = LUA_HELD_NONE;
            return fr;
        }
        opened(h);
        // The identity: the first cluster. An empty file has none (0), which reads as "no
        // check" next time; harmless, as a loop over it ends at the end with its first chunk.
        // A rewrite in place (`>` on the same name) that gets the same first cluster back goes
        // unnoticed: FatFs's next-free hint makes that unlikely, not impossible.
        h->id = h->f.obj.sclust;
    }
    if (expect && (h->id != expect || offset > f_size(&h->f))) {
        lua_held_release(h);                    // not the file the earlier chunks came from
        return LUA_HELD_FILE_CHANGED;
    }
    *id = h->id;
    if (offset != h->pos) {
        fr = f_lseek(&h->f, offset);
        if (fr == FR_OK)
            h->pos = offset;
    }
    if (fr == FR_OK)
        fr = f_read(&h->f, buf, cap, got);
    if (fr != FR_OK) {
        lua_held_release(h);
        return fr;
    }
    h->pos += *got;
    if (*got < cap) {                           // the end: let go of the file, keep the place
        close_open(h);
        h->ended = true;
    }
    return FR_OK;
}

// Pack one entry; false if it doesn't fit.
static bool pack(const FILINFO *fi, uint8_t *buf, uint32_t cap, uint32_t *used) {
    size_t need = 5 + strlen(fi->fname) + 1;
    if (*used + need > cap)
        return false;
    uint32_t size = fi->fsize > 0xffffffffu ? 0xffffffffu : (uint32_t)fi->fsize;
    memcpy(buf + *used, &size, 4);
    buf[*used + 4] = (fi->fattrib & AM_DIR) ? 1 : 0;
    memcpy(buf + *used + 5, fi->fname, need - 5);
    *used += (uint32_t)need;
    return true;
}

FRESULT lua_held_list(lua_held_t *h, const char *path, uint32_t offset, uint32_t card,
                      uint64_t now_us, uint8_t *buf, uint32_t cap, uint32_t *used,
                      int64_t *count) {
    *used = 0;
    *count = 0;
    bool held;
    FRESULT fr = same(h, LUA_HELD_DIR, path, card, &held);
    if (fr != FR_OK)
        return fr;
    h->used_us = now_us;
    if (held && offset != h->pos)
        lua_held_release(h), held = false;      // a jump: start the directory again
    if (held && h->ended)
        return FR_OK;                           // the end, already reached
    if (!held || !h->open) {                    // new, or closed while idle: open, skip to offset
        lua_held_release(h);
        take(h, LUA_HELD_DIR, path, card);
        h->used_us = now_us;
        h->opens++;
        fr = f_opendir(&h->d, path);
        if (fr != FR_OK) {
            h->kind = LUA_HELD_NONE;
            return fr;
        }
        opened(h);
        FILINFO fi;
        while (h->pos < offset && (fr = f_readdir(&h->d, &fi)) == FR_OK && fi.fname[0])
            h->pos++;
        if (fr != FR_OK) {
            lua_held_release(h);
            return fr;
        }
    }
    if (h->has_carry) {
        if (!pack(&h->carry, buf, cap, used))
            return FR_OK;                       // can't happen: one entry fits a page
        h->has_carry = false;
        (*count)++;
    }
    for (;;) {
        fr = f_readdir(&h->d, &h->carry);
        if (fr != FR_OK) {
            lua_held_release(h);
            return fr;
        }
        if (!h->carry.fname[0]) {               // the end: let go of the directory
            close_open(h);
            h->ended = true;
            break;
        }
        if (!pack(&h->carry, buf, cap, used)) {
            h->has_carry = true;                // the first of the next page
            break;
        }
        (*count)++;
    }
    h->pos += (uint64_t)*count;
    return FR_OK;
}
