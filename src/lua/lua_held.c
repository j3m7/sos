// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file or directory a script is reading, held open between requests (see lua_held.h).

#include "lua/lua_held.h"

#include <string.h>

#include "files/ffx.h"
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
        fs_close(&h->f);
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

bool lua_held_is_child(const lua_held_t *h, const char *path) {
    if (h->kind != LUA_HELD_DIR)
        return false;
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return false;
    size_t parent = slash == path ? 1 : (size_t)(slash - path);    // "/x": the root
    return strlen(h->path) == parent && !strncmp(h->path, path, parent);
}

void lua_held_suspend(lua_held_t *h) {
    close_open(h);
    h->has_carry = false;               // a directory reopened skips to `pos`: this entry is next
}

void lua_held_idle(lua_held_t *h, uint64_t now_us) {
    if (h->open && now_us - h->used_us >= LUA_HELD_IDLE_US)
        lua_held_suspend(h);
}

// Is `name`, as a script spelled it, the entry `fname`? FatFs matches names without case and
// drops trailing dots and spaces. Only ASCII is compared here: a name with other bytes that isn't
// byte for byte the same is NAME_UNSURE.
typedef enum { NAME_OTHER, NAME_SAME, NAME_UNSURE } name_match_t;

static char ascii_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

static name_match_t name_match(const char *name, const char *fname) {
    size_t n = strlen(name), f = strlen(fname);
    if (n == f && !memcmp(name, fname, n))
        return NAME_SAME;
    while (n && (name[n - 1] == '.' || name[n - 1] == ' '))
        n--;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)name[i] >= 0x80)
            return NAME_UNSURE;
    for (size_t i = 0; i < f; i++)
        if ((unsigned char)fname[i] >= 0x80)
            return NAME_UNSURE;
    if (n != f)
        return NAME_OTHER;
    for (size_t i = 0; i < n; i++)
        if (ascii_upper(name[i]) != ascii_upper(fname[i]))
            return NAME_OTHER;
    return NAME_SAME;
}

void lua_held_removed(lua_held_t *h, const char *path) {
    if (!h->has_carry || !lua_held_is_child(h, path))
        return;
    switch (name_match(strrchr(path, '/') + 1, h->carry.fname)) {
    case NAME_OTHER:                    // the next page still starts with it
        break;
    case NAME_SAME:                     // gone: the open directory is already past it
        h->has_carry = false;
        break;
    case NAME_UNSURE:                   // reopened at `pos`, the card says
        lua_held_suspend(h);
        break;
    }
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
        fs_err_t err = fs_open(&h->f, &FS_USER, path, FS_O_READ);
        if (err != FS_OK) {
            h->kind = LUA_HELD_NONE;
            return lua_held_fresult(err, path);
        }
        opened(h);
        // The identity: over FatFs the first cluster (fs_file_id(), decision 23). An empty file
        // has none (0), which reads as "no check" next time; harmless, as a loop over it ends at
        // the end with its first chunk. A rewrite in place (`>` on the same name) that gets the
        // same first cluster back goes unnoticed: FatFs's next-free hint makes that unlikely,
        // not impossible.
        fs_id_t fid = {0, 0};
        fs_file_id(&h->f, &fid);
        h->id = fid.ino;
    }
    if (expect && (h->id != expect || offset > fs_size(&h->f))) {
        lua_held_release(h);                    // not the file the earlier chunks came from
        return LUA_HELD_FILE_CHANGED;
    }
    *id = h->id;
    fs_err_t err = FS_OK;
    if (offset != h->pos) {
        err = fs_seek(&h->f, offset);       // past the end of a file open to read: at the end
        if (err == FS_OK)
            h->pos = offset;
    }
    if (err == FS_OK) {
        size_t n = 0;
        err = fs_read(&h->f, buf, cap, &n);
        *got = (UINT)n;
    }
    if (err != FS_OK) {
        lua_held_release(h);
        return lua_held_fresult(err, path);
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

// Where the entry f_readdir() just returned sits in its directory: the offset of its entry set,
// which exFAT's dir_read() leaves in blk_ofs (SOS mounts exFAT only, #969). FatFs frees a deleted
// entry's slots in place and never moves the sets after them, so a place kept as "after this
// entry" stays right whatever the script deletes (#990). Entries made between two pages: one in
// a slot after the place is seen, one in a freed slot before it isn't (tests/test_lua_held.c).
// That holds because a request that can make an entry in the held directory lets go of it first
// (lua_host.c serve()): an open DIR doesn't see its directory grow past the size it opened with.
#if !FF_FS_EXFAT
#error "lua_held.c needs exFAT: entry_place() is blk_ofs, which only exFAT's dir_read() sets"
#endif
static uint32_t entry_place(const DIR *d) {
    return d->blk_ofs;
}

// A directory just opened again, moved to the start of the last entry set handed out (the place
// is that set's offset + 1), so the skip loop after it reads one set or a few, not every set
// before the place (#1036). ffx_dir_seek() gets there by the cluster chain (the directory
// table's map when there is one), not by reading the entries. The set found there may be gone
// (freed, or overlapped by a newer set that starts earlier: dir_read() then skips its secondary
// entries to the next 0x85), which the skip loop's `at >= resume` already handles. FR_INT_ERR:
// the directory is now shorter than the place (one removed and made again with the same first
// cluster, which the identity check misses): rewind and read up to the place as before, so
// such a directory lists as it always did.
static FRESULT seek_place(lua_held_t *h, uint32_t resume) {
    FRESULT fr = ffx_dir_seek(&h->d, (resume - 1) & ~(uint32_t)31);
    if (fr == FR_INT_ERR) {
        h->seek_fallbacks++;
        fr = f_rewinddir(&h->d);
    }
    return fr;
}

// lua_held_list(); `retried`: this is the one retry by place after a kept directory failed, so
// any error now is raised.
static FRESULT list_page(lua_held_t *h, const char *path, uint32_t *resume, uint32_t *id,
                         uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                         uint32_t *used, int64_t *count, bool retried) {
    *used = 0;
    *count = 0;
    uint32_t expect = *id;
    bool held;
    FRESULT fr = same(h, LUA_HELD_DIR, path, card, &held);
    if (fr != FR_OK)
        return fr;
    h->used_us = now_us;
    if (held && (*resume != h->pos || (expect && expect != h->id)))
        lua_held_release(h), held = false;      // another place: open it again and find it
    if (held && h->ended) {
        *id = h->id;
        return FR_OK;                           // the end, already reached
    }
    // Kept open from the last page: another writer (a shell, SFTP) may have grown the directory
    // past the size the DIR opened with, which FatFs then reads as damage (FR_INT_ERR,
    // FR_NO_FILE). Such an error closes it and reads on by place, once, before it is believed.
    // Decided before the block below opens it: a directory opened for this page isn't kept.
    bool kept = held && h->open && !retried;
    if (!held || !h->open) {                    // new, or closed while idle: open, find the place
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
        // The identity: the first cluster (0 for the root). It stays when a directory grows (a
        // contiguous one turned into a FAT chain keeps its first cluster). One removed and made
        // again between pages may get the same first cluster back and go unnoticed, as a file
        // rewritten in place can for sos.lines.
        h->id = h->d.obj.sclust;
        if (expect && h->id != expect) {
            lua_held_release(h);                // not the directory the earlier pages came from
            return LUA_HELD_FILE_CHANGED;
        }
        h->pos = *resume;
        if (*resume) {
            fr = seek_place(h, *resume);
            if (fr != FR_OK) {
                lua_held_release(h);
                return fr;
            }
        }
        // Skip what was handed out: every entry at or before the place (resume - 1). The first
        // after it is the next one; an entry made since in a slot before the place is missed,
        // as a listing that reopens a directory would miss it anyway.
        while (*resume) {
            fr = f_readdir(&h->d, &h->carry);
            if (fr != FR_OK) {
                lua_held_release(h);
                return fr;
            }
            if (!h->carry.fname[0]) {
                close_open(h);
                h->ended = true;
                *id = h->id;
                return FR_OK;
            }
            uint32_t at = entry_place(&h->d);
            if (at >= *resume) {
                h->has_carry = true;
                h->carry_place = at;
                break;
            }
        }
    }
    *id = h->id;
    uint32_t last = 0;                          // the place of the last entry packed
    if (h->has_carry) {
        if (!pack(&h->carry, buf, cap, used))
            return FR_OK;                       // can't happen: one entry fits a page
        h->has_carry = false;
        last = h->carry_place;
        (*count)++;
    }
    for (;;) {
        fr = f_readdir(&h->d, &h->carry);
        if (fr != FR_OK && kept) {
            lua_held_suspend(h);                // the next request opens it again by place
            if (*count)
                break;
            return list_page(h, path, resume, id, card, now_us, buf, cap, used, count, true);
        }
        if (fr != FR_OK) {
            lua_held_release(h);
            return fr;
        }
        if (!h->carry.fname[0]) {               // the end: let go of the directory
            close_open(h);
            h->ended = true;
            break;
        }
        uint32_t at = entry_place(&h->d);
        if (!pack(&h->carry, buf, cap, used)) {
            h->has_carry = true;                // the first of the next page
            h->carry_place = at;
            break;
        }
        last = at;
        (*count)++;
    }
    if (*count) {
        h->pos = last + 1;
        *resume = (uint32_t)h->pos;
    }
    return FR_OK;
}

FRESULT lua_held_list(lua_held_t *h, const char *path, uint32_t *resume, uint32_t *id,
                      uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                      uint32_t *used, int64_t *count) {
    return list_page(h, path, resume, id, card, now_us, buf, cap, used, count, false);
}
