// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file or directory a script is reading, held open between requests (see script_held.h).

#include "script/script_held.h"

#include <string.h>

#include "files/files.h"
#include "files/holds.h"

// Whose the layer's calls are: the script's (script_held.h), or "nobody" when none was set.
static const fs_cred_t *held_who(const script_held_t *h) {
    return h->who ? h->who : &FS_USER;
}

// The handle is open: hold the files layer until it closes (#849).
static void opened(script_held_t *h) {
    h->open = true;
    h->hold = files_hold();
}

// Close the open file or directory, if any, and give its hold back (once: `open` goes false).
static void close_open(script_held_t *h) {
    if (!h->open)
        return;
    if (h->kind == SCRIPT_HELD_FILE)
        fs_close(&h->f);
    else if (h->kind == SCRIPT_HELD_DIR)
        fs_closedir(&h->d);
    h->open = false;
    files_release(h->hold);
}

void script_held_release(script_held_t *h) {
    close_open(h);
    h->ended = false;
    h->has_carry = false;
    h->kind = SCRIPT_HELD_NONE;
    h->path[0] = '\0';
    h->pos = 0;
}

bool script_held_is_child(const script_held_t *h, const char *path) {
    if (h->kind != SCRIPT_HELD_DIR)
        return false;
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1])
        return false;
    size_t parent = slash == path ? 1 : (size_t)(slash - path);    // "/x": the root
    return strlen(h->path) == parent && !strncmp(h->path, path, parent);
}

void script_held_suspend(script_held_t *h) {
    close_open(h);
    h->has_carry = false;               // a directory reopened skips to `pos`: this entry is next
}

void script_held_idle(script_held_t *h, uint64_t now_us) {
    if (h->open && now_us - h->used_us >= SCRIPT_HELD_IDLE_US)
        script_held_suspend(h);
}

// Is `path` held as `kind`, on `card`? A held path on another card is let go: SCRIPT_HELD_CARD_CHANGED.
static int same(script_held_t *h, script_held_kind_t kind, const char *path, uint32_t card,
                bool *held) {
    *held = h->kind == kind && !strcmp(h->path, path);
    if (*held && h->card != card) {
        script_held_release(h);
        *held = false;
        return SCRIPT_HELD_CARD_CHANGED;
    }
    if (!*held)
        script_held_release(h);
    return FS_OK;
}

static void take(script_held_t *h, script_held_kind_t kind, const char *path, uint32_t card) {
    h->kind = kind;
    h->card = card;
    h->ended = false;
    h->pos = 0;
    h->has_carry = false;
    strncpy(h->path, path, sizeof(h->path) - 1);
    h->path[sizeof(h->path) - 1] = '\0';
}

int script_held_read(script_held_t *h, const char *path, uint64_t offset, uint32_t card,
                  uint64_t now_us, void *buf, size_t cap, size_t *got) {
    script_file_mark_t mark;
    return script_held_read_id(h, path, offset, card, now_us, NULL, buf, cap, got, &mark);
}

// `path`'s modification time, folded into 32 bits, and its owner and mode (script_file_mark_t), into
// *mark. The fs_stat_t (296 bytes) is this frame's alone, not under the open file's reads.
static __attribute__((noinline)) fs_err_t mark_stat(const script_held_t *h, const char *path,
                                                    script_file_mark_t *mark) {
    fs_stat_t st;
    mark->mtime = 0;
    fs_err_t err = fs_stat(held_who(h), path, &st);
    if (err != FS_OK)
        return err;
    uint64_t t = (uint64_t)st.mtime.sec;
    mark->mtime = (uint32_t)(t ^ (t >> 32)) ^ st.mtime.nsec;
    mark->owner = (uint32_t)st.uid | (uint32_t)st.gid << 16;
    mark->mode = SCRIPT_MARK_MODE | (st.mode & 07777u);
    return FS_OK;
}

// May others change the code at `path`, just opened, that a script of root's is about to load? NULL: no, or it isn't asked.
static const char *untrusted(const script_held_t *h, const char *path) {
    if (h->what_for == SCRIPT_READ_TO_RUN ? !h->alone : h->what_for != SCRIPT_READ_MODULE || !fs_cred_is_root(held_who(h)))
        return NULL;
    // There "root's" says nothing about who wrote it (permissions.md §6): the card may have been changed under the script.
    if (fs_card_not_adopted())
        return "is on a card that isn't adopted";
    return files_untrusted_why(held_who(h), 0, path, NULL, 0);
}

// Is the file as `now` found it not the one `was` (the previous chunk's mark) came from, for a
// read at `offset` of a file `size` bytes long? (script_held_read_id())
static bool file_changed(const script_file_mark_t *was, const script_file_mark_t *now,
                         uint64_t offset, uint64_t size) {
    static const script_file_mark_t none;
    if (!was || !memcmp(was, &none, sizeof(none)))
        return false;                           // nothing to compare (sos.copy, require)
    return was->ino != now->ino || was->gen != now->gen     // replaced
           || offset > size                                  // cut below the place
           || now->size < was->size                          // cut: no append shrinks it
           || (now->size == was->size && now->mtime != was->mtime)    // rewritten in place
           || (was->mode && (was->owner != now->owner || was->mode != now->mode));  // given away
                                                                                   // or re-marked
}

int script_held_read_id(script_held_t *h, const char *path, uint64_t offset, uint32_t card,
                     uint64_t now_us, const script_file_mark_t *expect, void *buf, size_t cap,
                     size_t *got, script_file_mark_t *mark) {
    *got = 0;
    bool held;
    int r = same(h, SCRIPT_HELD_FILE, path, card, &held);
    if (r != FS_OK)
        return r;
    h->used_us = now_us;
    // Offset 0 is always a new reading: no loop asks for it twice. The file may have changed since its
    // end was reached, or been renamed while open, and the name may be another file's now.
    if (held && offset == 0) {
        script_held_release(h);
        held = false;
    }
    // Code is tested at an open of its own: a handle opened for something else is let go and opened again
    // for it (permissions.md §4).
    const uint8_t what_for = h->what_for;
    if (held && what_for != SCRIPT_READ_DATA && h->opened_for != what_for) {
        script_held_release(h);
        held = false;
    }
    if (held && h->ended && offset == h->pos) {
        if (file_changed(expect, &h->mark, 0, 0))     // the end, already reached: nothing more
            return SCRIPT_HELD_FILE_CHANGED;
        *mark = h->mark;
        return FS_OK;
    }
    if (!held || !h->open) {                    // new, or closed (its end, or idle): open
        script_held_release(h);
        take(h, SCRIPT_HELD_FILE, path, card);
        h->used_us = now_us;
        h->opens++;
        fs_err_t err = fs_open(&h->f, held_who(h), path, FS_O_READ | (what_for == SCRIPT_READ_TO_RUN ? FS_O_EXEC : 0));
        if (err != FS_OK) {
            h->kind = SCRIPT_HELD_NONE;
            return (int)err;
        }
        h->opened_for = what_for;
        opened(h);
        h->why = untrusted(h, path);
        if (h->why) {
            script_held_release(h);
            return SCRIPT_HELD_UNTRUSTED;
        }
        // The mark (script_file_mark_t). The time is read with the file open: nobody can open it
        // to write meanwhile (FS_BUSY, or this read is FS_REVOKED), so it is this open's.
        fs_id_t fid = {0, 0};
        fs_file_id(&h->f, &fid);
        uint64_t size = fs_size(&h->f);
        h->mark.ino = fid.ino;
        h->mark.gen = fid.gen;
        h->mark.size = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;
        err = mark_stat(h, path, &h->mark);
        if (err != FS_OK) {
            script_held_release(h);
            return (int)err;
        }
    }
    if (file_changed(expect, &h->mark, offset, fs_size(&h->f))) {
        script_held_release(h);                    // not the file the earlier chunks came from
        return SCRIPT_HELD_FILE_CHANGED;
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
        script_held_release(h);
        return (int)err;
    }
    *mark = h->mark;
    h->pos += *got;
    if (*got < cap) {                           // the end: let go of the file, keep the place
        close_open(h);
        h->ended = true;
    }
    return FS_OK;
}

// Pack one name; false if it doesn't fit.
static bool pack(const fs_stat_t *st, uint8_t *buf, uint32_t cap, uint32_t *used) {
    size_t need = strlen(st->name) + 1;
    if (*used + need > cap)
        return false;
    memcpy(buf + *used, st->name, need);
    *used += (uint32_t)need;
    return true;
}

// The place after the entry fs_readdir() just returned: fs_dir_tell(), the entry's hash key
// (listings go in hash order). An entry made or deleted anywhere leaves the others' keys, so a
// place kept as "after this entry" stays right whatever the script deletes (#990). Entries made
// between two pages: one whose key is after the place is seen, one before it isn't
// (tests/test_script_held.c). A request that can make an entry in the held directory lets go of it
// first (script_host.c serve()), as FatFs needed: its places were byte offsets, and an open FatFs
// DIR didn't see its directory grow past the size it opened with.
static uint64_t entry_place(const script_held_t *h) {
    return fs_dir_tell(&h->d);
}

// A directory just opened again, moved to the place (#1036): fs_dir_seek() goes to the key, not by
// reading the entries before it. The entry there may be gone, which leaves the next entry after the
// place first; a place past the last key reads as the end. A place is the backend's own
// (fs_dir_tell() after an entry), passed back unchanged. One the backend refuses (FS_INVAL: not a
// place it gave, which only a damaged iterator on core 1 could send) ends the listing, as a place
// past the end does, rather than reading as "invalid name".
static fs_err_t seek_place(script_held_t *h, uint64_t resume) {
    return fs_dir_seek(&h->d, resume);
}

// script_held_list(); `retried`: this is the one retry by place after a kept directory failed, so
// any error now is raised.
static int list_page(script_held_t *h, const char *path, uint64_t *resume, uint32_t *id,
                     uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                     uint32_t *used, int64_t *count, bool retried) {
    *used = 0;
    *count = 0;
    uint32_t expect = *id;
    bool held;
    int r = same(h, SCRIPT_HELD_DIR, path, card, &held);
    if (r != FS_OK)
        return r;
    h->used_us = now_us;
    // Another place: open it again and find it. An empty directory's end is its start too: a new listing.
    if (held && (*resume != h->pos || (expect && expect != h->id) || (h->ended && !*resume)))
        script_held_release(h), held = false;
    if (held && h->ended) {
        *id = h->id;
        return FS_OK;                           // the end, already reached
    }
    // Kept open from the last page: an error on it closes it and reads on by place, once, before
    // it is believed. (FatFs read a directory another writer had grown past the size its DIR
    // opened with as damage, FS_CORRUPT or FS_NOENT through the layer.)
    // Decided before the block below opens it: a directory opened for this page isn't kept.
    bool kept = held && h->open && !retried;
    if (!held || !h->open) {                    // new, or closed while idle: open, find the place
        script_held_release(h);
        take(h, SCRIPT_HELD_DIR, path, card);
        h->used_us = now_us;
        h->opens++;
        fs_err_t err = fs_opendir(&h->d, held_who(h), path);
        if (err != FS_OK) {
            h->kind = SCRIPT_HELD_NONE;
            return (int)err;
        }
        opened(h);
        // The identity (fs_dir_id()): the inode number, which stays when a directory grows. One
        // removed and made again between pages may get the same inode back and go unnoticed
        // (the generation isn't kept here).
        fs_id_t fid = {0, 0};
        fs_dir_id(&h->d, &fid);
        h->id = fid.ino;
        if (expect && h->id != expect) {
            script_held_release(h);                // not the directory the earlier pages came from
            return SCRIPT_HELD_FILE_CHANGED;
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
                script_held_release(h);
                return (int)err;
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
            script_held_suspend(h);                // the next request opens it again by place
            if (*count)
                break;
            return list_page(h, path, resume, id, card, now_us, buf, cap, used, count, true);
        }
        if (err != FS_OK) {
            script_held_release(h);
            return (int)err;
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

int script_held_list(script_held_t *h, const char *path, uint64_t *resume, uint32_t *id,
                  uint32_t card, uint64_t now_us, uint8_t *buf, uint32_t cap,
                  uint32_t *used, int64_t *count) {
    return list_page(h, path, resume, id, card, now_us, buf, cap, used, count, false);
}
