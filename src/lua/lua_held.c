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
        fs_close(&h->f);
    else if (h->kind == LUA_HELD_DIR)
        fs_closedir(&h->d);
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
    switch (name_match(strrchr(path, '/') + 1, h->carry.name)) {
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
static int same(lua_held_t *h, lua_held_kind_t kind, const char *path, uint32_t card,
                bool *held) {
    *held = h->kind == kind && !strcmp(h->path, path);
    if (*held && h->card != card) {
        lua_held_release(h);
        *held = false;
        return LUA_HELD_CARD_CHANGED;
    }
    if (!*held)
        lua_held_release(h);
    return FS_OK;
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

int lua_held_read(lua_held_t *h, const char *path, uint64_t offset, uint32_t card,
                  uint64_t now_us, void *buf, size_t cap, size_t *got) {
    lua_file_mark_t mark;
    return lua_held_read_id(h, path, offset, card, now_us, NULL, buf, cap, got, &mark);
}

// `path`'s modification time, its halves xored (lua_file_mark_t), into *mtime. The fs_stat_t
// (288 bytes) is this frame's alone, not under the open file's reads.
static __attribute__((noinline)) fs_err_t mark_time(const char *path, uint32_t *mtime) {
    fs_stat_t st;
    *mtime = 0;
    fs_err_t err = fs_stat(&FS_USER, path, &st);
    if (err != FS_OK)
        return err;
    uint64_t t = (uint64_t)st.mtime;
    *mtime = (uint32_t)(t ^ (t >> 32));
    return FS_OK;
}

// Is the file as `now` found it not the one `was` (the previous chunk's mark) came from, for a
// read at `offset` of a file `size` bytes long? (lua_held_read_id())
static bool file_changed(const lua_file_mark_t *was, const lua_file_mark_t *now,
                         uint64_t offset, uint64_t size) {
    static const lua_file_mark_t none;
    if (!was || !memcmp(was, &none, sizeof(none)))
        return false;                           // nothing to compare (sos.read, require)
    return was->ino != now->ino || was->gen != now->gen     // replaced
           || offset > size                                  // cut below the place
           || now->size < was->size                          // cut: no append shrinks it
           || (now->size == was->size && now->mtime != was->mtime);    // rewritten in place
}

int lua_held_read_id(lua_held_t *h, const char *path, uint64_t offset, uint32_t card,
                     uint64_t now_us, const lua_file_mark_t *expect, void *buf, size_t cap,
                     size_t *got, lua_file_mark_t *mark) {
    *got = 0;
    bool held;
    int r = same(h, LUA_HELD_FILE, path, card, &held);
    if (r != FS_OK)
        return r;
    h->used_us = now_us;
    if (held && h->ended && offset == h->pos) {
        if (file_changed(expect, &h->mark, 0, 0))     // the end, already reached: nothing more
            return LUA_HELD_FILE_CHANGED;
        *mark = h->mark;
        return FS_OK;
    }
    if (!held || !h->open) {                    // new, or closed (its end, or idle): open
        lua_held_release(h);
        take(h, LUA_HELD_FILE, path, card);
        h->used_us = now_us;
        h->opens++;
        fs_err_t err = fs_open(&h->f, &FS_USER, path, FS_O_READ);
        if (err != FS_OK) {
            h->kind = LUA_HELD_NONE;
            return err;
        }
        opened(h);
        // The mark (lua_file_mark_t). The time is read with the file open: nobody can open it
        // to write meanwhile (FS_BUSY), so it is this open's.
        fs_id_t fid = {0, 0};
        fs_file_id(&h->f, &fid);
        uint64_t size = fs_size(&h->f);
        h->mark.ino = fid.ino;
        h->mark.gen = fid.gen;
        h->mark.size = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;
        err = mark_time(path, &h->mark.mtime);
        if (err != FS_OK) {
            lua_held_release(h);
            return err;
        }
    }
    if (file_changed(expect, &h->mark, offset, fs_size(&h->f))) {
        lua_held_release(h);                    // not the file the earlier chunks came from
        return LUA_HELD_FILE_CHANGED;
    }
    fs_err_t err = FS_OK;
    if (offset != h->pos) {
        err = fs_seek(&h->f, offset);       // past the end of a file open to read: at the end
        if (err == FS_OK)
            h->pos = offset;
    }
    if (err == FS_OK)
        err = fs_read(&h->f, buf, cap, got);
    if (err != FS_OK) {
        lua_held_release(h);
        return err;
    }
    *mark = h->mark;
    h->pos += *got;
    if (*got < cap) {                           // the end: let go of the file, keep the place
        close_open(h);
        h->ended = true;
    }
    return FS_OK;
}

// Pack one entry; false if it doesn't fit.
static bool pack(const fs_stat_t *st, uint8_t *buf, uint32_t cap, uint32_t *used) {
    size_t need = 5 + strlen(st->name) + 1;
    if (*used + need > cap)
        return false;
    uint32_t size = st->size > 0xffffffffu ? 0xffffffffu : (uint32_t)st->size;
    memcpy(buf + *used, &size, 4);
    buf[*used + 4] = st->kind == FS_KIND_DIR ? 1 : 0;
    memcpy(buf + *used + 5, st->name, need - 5);
    *used += (uint32_t)need;
    return true;
}

// The place after the entry fs_readdir() just returned: fs_dir_tell(), over FatFs the offset just
// past the entry's set (or its last slot, when the set ends the directory's space; a seek there
// lands on a secondary entry, which FatFs's dir_read() skips). FatFs frees a deleted entry's
// slots in place and never moves the sets after them, so a place kept as "after this entry"
// stays right whatever the script deletes (#990). Entries made between two pages: one in a slot
// after the place is seen, one in a freed slot before it isn't (tests/test_lua_held.c). That
// holds because a request that can make an entry in the held directory lets go of it first
// (lua_host.c serve()): an open FatFs DIR doesn't see its directory grow past the size it opened
// with. Over ext4 the place is the entry's hash key (listings go in hash order): an entry made or
// deleted anywhere leaves the others' keys, so the rule holds there too, whatever moves.
static uint64_t entry_place(const lua_held_t *h) {
    return fs_dir_tell(&h->d);
}

// A directory just opened again, moved to the place (#1036): fs_dir_seek() gets there by the
// cluster chain over FatFs (the directory table's map when there is one), not by reading the
// entries before it. The set found there may be gone (freed, or overlapped by a newer set that
// starts earlier: FatFs's dir_read() then skips its secondary entries to the next set), which
// leaves the next entry after the place first. A place at or past the directory's end (one
// removed and made again with the same identity, shorter) reads as the end. A place is the
// backend's own (fs_dir_tell() after an entry), passed back unchanged: over ext4 it is no
// multiple of FatFs's 32-byte entries. One the backend refuses (FS_INVAL: not a place it gave,
// which only a damaged iterator on core 1 could send) ends the listing, as a place past the end
// does, rather than reading as "invalid name".
static fs_err_t seek_place(lua_held_t *h, uint64_t resume) {
    return fs_dir_seek(&h->d, resume);
}

// lua_held_list(); `retried`: this is the one retry by place after a kept directory failed, so
// any error now is raised.
static int list_page(lua_held_t *h, const char *path, uint64_t *resume, uint32_t *id,
                     uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                     uint32_t *used, int64_t *count, bool retried) {
    *used = 0;
    *count = 0;
    uint32_t expect = *id;
    bool held;
    int r = same(h, LUA_HELD_DIR, path, card, &held);
    if (r != FS_OK)
        return r;
    h->used_us = now_us;
    if (held && (*resume != h->pos || (expect && expect != h->id)))
        lua_held_release(h), held = false;      // another place: open it again and find it
    if (held && h->ended) {
        *id = h->id;
        return FS_OK;                           // the end, already reached
    }
    // Kept open from the last page: another writer (a shell, SFTP) may have grown the directory
    // past the size the FatFs DIR opened with, which FatFs then reads as damage (FS_CORRUPT or
    // FS_NOENT through the layer). Such an error closes it and reads on
    // by place, once, before it is believed.
    // Decided before the block below opens it: a directory opened for this page isn't kept.
    bool kept = held && h->open && !retried;
    if (!held || !h->open) {                    // new, or closed while idle: open, find the place
        lua_held_release(h);
        take(h, LUA_HELD_DIR, path, card);
        h->used_us = now_us;
        h->opens++;
        fs_err_t err = fs_opendir(&h->d, &FS_USER, path);
        if (err != FS_OK) {
            h->kind = LUA_HELD_NONE;
            return err;
        }
        opened(h);
        // The identity (fs_dir_id()): over FatFs the first cluster (0 for the root). It stays
        // when a directory grows (a contiguous one turned into a FAT chain keeps its first
        // cluster). One removed and made again between pages may get the same first cluster
        // back and go unnoticed, as a file rewritten in place can for sos.lines.
        fs_id_t fid = {0, 0};
        fs_dir_id(&h->d, &fid);
        h->id = fid.ino;
        if (expect && h->id != expect) {
            lua_held_release(h);                // not the directory the earlier pages came from
            return LUA_HELD_FILE_CHANGED;
        }
        // At the place, the next entry is the first after what was handed out; an entry made
        // since in a slot before the place is missed, as a listing that reopens a directory
        // would miss it anyway.
        h->pos = *resume;
        if (*resume) {
            err = seek_place(h, *resume);
            if (err == FS_INVAL) {              // not a place: the end (above)
                close_open(h);
                h->ended = true;
                *id = h->id;
                return FS_OK;
            }
            if (err != FS_OK) {
                lua_held_release(h);
                return err;
            }
        }
    }
    *id = h->id;
    uint64_t last = 0;                          // the place after the last entry packed
    if (h->has_carry) {
        if (!pack(&h->carry, buf, cap, used))
            return FS_OK;                       // can't happen: one entry fits a page
        h->has_carry = false;
        last = h->carry_place;
        (*count)++;
    }
    for (;;) {
        fs_err_t err = fs_readdir(&h->d, &h->carry);
        if (err != FS_OK && kept) {
            lua_held_suspend(h);                // the next request opens it again by place
            if (*count)
                break;
            return list_page(h, path, resume, id, card, now_us, buf, cap, used, count, true);
        }
        if (err != FS_OK) {
            lua_held_release(h);
            return err;
        }
        if (!h->carry.name[0]) {                // the end: let go of the directory
            close_open(h);
            h->ended = true;
            break;
        }
        uint64_t at = entry_place(h);
        if (!pack(&h->carry, buf, cap, used)) {
            h->has_carry = true;                // the first of the next page
            h->carry_place = at;
            break;
        }
        last = at;
        (*count)++;
    }
    if (*count) {
        h->pos = last;
        *resume = last;
    }
    return FS_OK;
}

int lua_held_list(lua_held_t *h, const char *path, uint64_t *resume, uint32_t *id,
                  uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                  uint32_t *used, int64_t *count) {
    return list_page(h, path, resume, id, card, now_us, buf, cap, used, count, false);
}
