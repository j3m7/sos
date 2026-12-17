// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `edit <file>`: connects the editor (editor.c) to a shell and the card. The file is read whole
// into RAM, edited there, and written back on Ctrl-S through a temporary file, so an interrupted
// save never leaves half a file under the real name.
//
// The editor is a view of the full-screen host (fshost.c), which runs it as a raw-mode shell job:
// keys arrive through edit_key(), and the host sends the screen and owns the terminal side (the
// alternate screen, the size query, held log messages).

#include "edit/edit.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/editor.h"
#include "edit/fshost.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"

#define PATH_LEN        256
#define TMP_SUFFIX      ".~edit"
// Memory: the editor's buffer is allocated whole when the file is opened (editor_open()), for
// the file plus GROWTH of typing room, so a small file costs little while an editor sits open
// for an hour. Less when the heap has less to spare: HEAP_RESERVE is left free (a TLS handshake
// needs about this much, see docs/tls.md), so an editor can't take what SSH and HTTPS need to
// keep working; and if a block that size can't be had (the heap is fragmented), the room is
// halved down to MIN_ROOM before giving up. Save and open again for more room.
#define GROWTH          (32 * 1024)
#define MIN_ROOM        1024

typedef struct {
    editor_t ed;
    char path[PATH_LEN];
    fs_file_t file;                 // the file read in, or <file>.~edit written
    files_card_t card;              // the card the file is on: opened from, or last saved to
    files_card_t warned;            // a save on this other card was refused once (#446)
    // The file as it was when opened or last saved (#539): a save first checks it is still so,
    // and asks once if not (changed over SFTP, from Lua, in another shell).
    bool known;                     // there was a file then
    uint64_t known_size;
    int64_t known_mtime;            // UTC seconds, from FAT's date and time (2 s steps)
    bool overwrite_ok;              // asked: Ctrl-S again saves over the change
    // <file>.~edit is ours to replace: left by this editor's own save, or the leftover this
    // session was opened from. Otherwise a file of that name is someone's, and stays (#539).
    bool tmp_ours;
} edit_t;

// The editor's own block back to the heap, zeroed first: it may hold text of the file too (the
// find and replace strings, the status line); editor_free() zeroes the text's blocks the same way,
// and the host its own (the save and draw buffer, the row scratch).
static void edit_release(edit_t *e) {
    volatile unsigned char *v = (volatile unsigned char *)e;
    for (size_t n = sizeof(*e); n--;)
        *v++ = 0;
    heap_release(HEAP_EDIT, e);
}

// A size for a message: whole KB once rounding down loses under a tenth, else bytes.
static const char *size_text(char *buf, size_t cap, size_t n) {
    if (n >= 10 * 1024)
        snprintf(buf, cap, "%lu KB", (unsigned long)(n / 1024));
    else
        snprintf(buf, cap, "%lu bytes", (unsigned long)n);
    return buf;
}

// What is at `path` as `who` sees it: whether it is a directory, its size and modification time,
// or why not. The root is FS_INVAL, as FatFs's f_stat() answered it ("edit: /: invalid name").
// Not inlined: the fs_stat_t (288 bytes) is in this frame only, not in edit_command()'s.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  bool *dir, uint64_t *size, int64_t *mtime) {
    if (!strcmp(path, "/"))
        return FS_INVAL;
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return err;
    *dir = st.kind == FS_KIND_DIR;
    *size = st.size;
    *mtime = st.mtime;
    return FS_OK;
}

// --- saving --------------------------------------------------------------------------------------

// What the file is now, for edit_t.known: false if it isn't there.
static bool file_now(const fs_cred_t *who, const char *path, uint64_t *size, int64_t *mtime) {
    bool dir = false;
    return stat_at(who, path, &dir, size, mtime) == FS_OK && !dir;
}

static void remember(shell_t *sh, edit_t *e) {
    e->known = file_now(files_cred(sh), e->path, &e->known_size, &e->known_mtime);
    e->overwrite_ok = false;
}

// Changed since it was opened or saved: another size or time, or there now and not then (a
// file removed since doesn't count: saving puts it back). FAT keeps times to 2 s, so a rewrite of
// the same size within the same 2 s isn't seen.
static bool changed_since(shell_t *sh, const edit_t *e) {
    uint64_t size = 0;
    int64_t mtime = 0;
    if (!file_now(files_cred(sh), e->path, &size, &mtime))
        return false;
    return !e->known || size != e->known_size || mtime != e->known_mtime;
}

// `buf`: the host's terminal buffer, free while a key is handled (nothing is drawn meanwhile).
static void save(shell_t *sh, edit_t *e, char *buf, size_t cap) {
    char tmp[PATH_LEN + sizeof(TMP_SUFFIX)];
    char msg[PATH_LEN + 96];    // whole: editor_message() cuts it on a character boundary (#886)
    snprintf(tmp, sizeof(tmp), "%s%s", e->path, TMP_SUFFIX);
    if (!files_write_allowed(sh, e->path) || !files_write_allowed(sh, tmp)) {
        editor_saved(&e->ed, false, "not saved: this path can only be changed on the console");
        return;
    }
    if (!sdcard_mount(NULL)) {
        editor_saved(&e->ed, false, "not saved: no card");
        return;
    }
    // A card pulled and one put back since the file was opened (#446): the name may be another
    // card's file now. Say so once; Ctrl-S again on the same card saves onto it.
    files_card_t now = files_card();
    if (now != e->card && now != e->warned) {
        e->warned = now;
        editor_saved(&e->ed, false, "not saved: " FILES_CARD_CHANGED "; Ctrl-S again saves "
                                    "onto the card now in");
        return;
    }
    if (!e->overwrite_ok && changed_since(sh, e)) {
        e->overwrite_ok = true;
        editor_saved(&e->ed, false, "not saved: the file changed on the card since it was "
                                    "opened; Ctrl-S again saves over it");
        return;
    }
    const fs_cred_t *who = files_cred(sh);
    files_hold_t hold = files_hold();
    // A new file only: <file>.~edit that isn't ours is someone's file, not a leftover (#539).
    // A short write is FS_NOSPC: the card is full.
    const unsigned excl = FS_O_WRITE | FS_O_CREATE | FS_O_EXCL;
    fs_err_t err = fs_open(&e->file, who, tmp, excl);
    if (err == FS_EXIST && e->tmp_ours && fs_remove(who, tmp) == FS_OK)
        err = fs_open(&e->file, who, tmp, excl);
    if (err == FS_EXIST) {
        files_release(hold);
        snprintf(msg, sizeof(msg), "not saved: %s is in the way (move or remove it)",
                 path_basename(tmp));
        editor_saved(&e->ed, false, msg);
        return;
    }
    if (err == FS_OK) {
        size_t pos = 0, n;
        while (err == FS_OK && (n = editor_export(&e->ed, &pos, buf, cap)) > 0) {
            size_t wrote;
            err = fs_write(&e->file, buf, n, &wrote);  // short: FS_NOSPC, the card full
            if (err == FS_OK && wrote != n)
                err = FS_NOSPC;
        }
        fs_err_t cr = fs_close(&e->file);
        if (err == FS_OK)
            err = cr;
        if (err != FS_OK) {
            fs_remove(who, tmp);
        } else {
            // FatFs can't rename over a file: remove the old one first. If the rename then
            // fails, the text is safe under the temporary name.
            fs_err_t ur = fs_remove(who, e->path);
            if (ur != FS_OK && ur != FS_NOENT) {
                fs_remove(who, tmp);
                err = ur;
            } else if ((err = fs_rename(who, tmp, e->path, 0)) != FS_OK) {
                // Still "modified": quitting warns, and Ctrl-S tries again.
                e->tmp_ours = true;
                files_release(hold);
                snprintf(msg, sizeof(msg), "only saved as %s: %s", path_basename(tmp),
                         fs_strerror(err));
                editor_saved(&e->ed, false, msg);
                return;
            }
        }
    }
    files_release(hold);
    if (err == FS_OK) {
        e->card = now;                  // the file is on this card now
        e->tmp_ours = false;            // renamed away
        remember(sh, e);                // the next save compares with this one
    }
    if (err == FS_OK)
        snprintf(msg, sizeof(msg), "saved, %lu bytes", (unsigned long)editor_saved_len(&e->ed));
    else
        snprintf(msg, sizeof(msg), "not saved: %s", fs_strerror(err));
    editor_saved(&e->ed, err == FS_OK, msg);
}

// --- the view ----------------------------------------------------------------------------------

static void edit_key(fshost_t *h, void *self, int key) {
    edit_t *e = self;
    switch (editor_key(&e->ed, key)) {
    case EDITOR_SAVE:
        save(fshost_shell(h), e, h->term.out, sizeof(h->term.out));
        break;
    case EDITOR_QUIT:
        fshost_close(h, 0);
        break;
    case EDITOR_RESIZE:
        fshost_ask_size(h);
        break;
    case EDITOR_NONE:
        break;
    }
}

static void edit_resize(void *self, int rows, int cols) {
    editor_resize(&((edit_t *)self)->ed, rows, cols);
}

static void edit_log_waiting(void *self, int n) {
    editor_set_log_waiting(&((edit_t *)self)->ed, n);
}

static void edit_message(void *self, const char *msg) {
    editor_message(&((edit_t *)self)->ed, msg);
}

static void edit_free(void *self) {
    edit_t *e = self;
    editor_free(&e->ed);
    edit_release(e);
}

// No step: the editor has nothing to do without a key.
static const fsview_ops_t edit_ops = {
    .key = edit_key,
    .resize = edit_resize,
    .log_waiting = edit_log_waiting,
    .message = edit_message,
    .free = edit_free,
};

// --- the command ---------------------------------------------------------------------------------

// The most text the editor may hold now: what the heap can spare, up to EDITOR_MAX_TEXT.
static size_t text_limit(void) {
    size_t free = heap_free();
    size_t keep = heap_reserve();                       // more while TLS connections open (#763)
    size_t limit = free > keep ? free - keep : 0;
    return limit > EDITOR_MAX_TEXT ? EDITOR_MAX_TEXT : limit;
}

// Whether the file is there and can be edited, and its size. False after saying why; true with
// *exists false for a file that isn't there (if that's allowed).
static bool stat_file(shell_t *sh, const char *path, bool quiet_missing, bool *exists, size_t *size) {
    bool dir = false;
    uint64_t fsize = 0;
    int64_t mtime;
    fs_err_t err = stat_at(files_cred(sh), path, &dir, &fsize, &mtime);
    *exists = err == FS_OK;
    *size = 0;
    if (err == FS_NOENT && quiet_missing)
        return true;                        // a new file
    if (err != FS_OK) {
        shell_printf(sh, "edit: %s: %s\n", path, fs_strerror(err));
        return false;
    }
    if (dir) {
        shell_printf(sh, "edit: %s: is a directory\n", path);
        return false;
    }
    // Sizes are 64 bits (exFAT): compared before the narrowing, so 4 GB + n doesn't pass as n.
    if (fsize > (uint64_t)EDITOR_MAX_TEXT) {
        shell_printf(sh, "edit: %s: too big to edit (%llu KB, %u KB at most)\n", path,
                     (unsigned long long)(fsize / 1024), EDITOR_MAX_TEXT / 1024);
        return false;
    }
    *size = (size_t)fsize;
    return true;
}

// Open the editor on `size` bytes read from `path` (0 bytes and no path: a new file), straight
// into the editor's buffer. The status bar shows e->path whichever file the text came from, and
// so do the messages here. False after saying why; the editor is then free.
static bool read_file(shell_t *sh, edit_t *e, const char *path, size_t size) {
    size_t most = text_limit();
    char a[24], b[24];
    if (size > EDITOR_MAX_TEXT) {
        shell_printf(sh, "edit: %s: too big to edit (%s, %u KB at most)\n", e->path,
                     size_text(a, sizeof(a), size), EDITOR_MAX_TEXT / 1024);
        return false;
    }
    if (most < size + MIN_ROOM) {
        heap_reclaim();                     // the directory tables give way (#1008)
        most = text_limit();
    }
    if (most < size + MIN_ROOM) {
        shell_printf(sh, "edit: %s: not enough free memory to edit it (%s, %s free for the "
                     "editor)\n", e->path, size_text(a, sizeof(a), size), size_text(b, sizeof(b), most));
        return false;
    }
    size_t room = GROWTH;
    if (most - size < room)
        room = most - size;
    char *fill;
    while (!(fill = editor_open(&e->ed, e->path, size, size + room)) && room / 2 >= MIN_ROOM)
        room /= 2;                          // fragmented: a smaller block may still be had
    if (!fill) {
        shell_printf(sh, "edit: %s: out of memory: no block of %s free (%s in all); closing an SSH "
                     "session may help\n", e->path, size_text(a, sizeof(a), size + room),
                     size_text(b, sizeof(b), most));
        return false;
    }
    if (path) {
        size_t got = 0;
        fs_err_t err = fs_open(&e->file, files_cred(sh), path, FS_O_READ);
        if (err == FS_OK && fs_size(&e->file) != size) {    // grown since stat_file() (SFTP, HTTP)
            fs_close(&e->file);
            shell_printf(sh, "edit: %s: changed while opening, try again\n", path);
            editor_free(&e->ed);
            return false;
        }
        if (err == FS_OK) {
            err = fs_read(&e->file, fill, size, &got);
            fs_close(&e->file);
        }
        if (err != FS_OK || got != size) {
            shell_printf(sh, "edit: %s: %s\n", path, err != FS_OK ? fs_strerror(err) : "short read");
            editor_free(&e->ed);
            return false;
        }
    }
    editor_opened(&e->ed);
    return true;
}

// Open the file in the editor and run it as the host's first view. False after saying why: `e`
// and the host are the caller's to free.
static bool start(shell_t *sh, edit_t *e, const char *file, fshost_t *h) {
    if (!path_resolve(sh->cwd, file, e->path, sizeof(e->path))) {
        shell_printf(sh, "path too long\n");
        return false;
    }
    if (strlen(e->path) + sizeof(TMP_SUFFIX) > PATH_LEN) {
        shell_printf(sh, "edit: path too long\n");
        return false;
    }
    bool exists;
    size_t size;
    if (!sdcard_mount(sh) || !stat_file(sh, e->path, true, &exists, &size)) {
        return false;
    }
    e->card = files_card();
    // A save interrupted (power lost) between removing the old file and renaming the new one
    // leaves the text only in <file>.~edit: open that instead of an empty file. If the first
    // save of a new file was interrupted while writing, it's partial: the message says so.
    char tmp[PATH_LEN + sizeof(TMP_SUFFIX)];
    snprintf(tmp, sizeof(tmp), "%s%s", e->path, TMP_SUFFIX);
    const fs_cred_t *who = files_cred(sh);
    uint64_t tsize;
    int64_t tmtime;
    bool tmp_left = file_now(who, tmp, &tsize, &tmtime);
    bool recovered = tmp_left && !exists;
    // Both there, the .~edit newer: a finished save whose rename was cut short (the old file
    // still in place). Open the newer text; Ctrl-S installs it (#539).
    bool finished = false;
    if (tmp_left && exists) {
        uint64_t osize;
        int64_t omtime;
        if (file_now(who, e->path, &osize, &omtime) && tmtime > omtime)
            finished = recovered = true;
    }
    bool ok;
    if (recovered) {
        bool tmp_exists;
        ok = stat_file(sh, tmp, false, &tmp_exists, &size) && read_file(sh, e, tmp, size);
    } else {
        ok = read_file(sh, e, exists ? e->path : NULL, size);
    }
    if (!ok) {
        return false;
    }
    bool is_new = !exists && !recovered;
    remember(sh, e);                        // the file as opened (#539)
    if (recovered) {
        e->ed.modified = true;              // saving puts it under the real name
        e->tmp_ours = true;                 // and replaces the leftover
    }
    if (!files_write_allowed(sh, e->path))
        editor_message(&e->ed, "read only: this path can only be changed on the console");
    else if (finished)
        editor_message(&e->ed, "a finished save wasn't renamed: this is " TMP_SUFFIX
                       ", newer than the file; Ctrl-S installs it");
    else if (recovered)
        editor_message(&e->ed, "recovered from an interrupted save (" TMP_SUFFIX
                       "), may be incomplete: Ctrl-S saves it");
    else if (tmp_left)
        editor_message(&e->ed, TMP_SUFFIX " is beside it (an interrupted save, or a file of that "
                       "name): saving needs it moved or removed");
    else if (is_new)
        editor_message(&e->ed, "new file; Ctrl-S save, Ctrl-Q quit, Ctrl-F find, Ctrl-R replace, "
                               "Ctrl-L redraw");
    fshost_run(h, sh, &edit_ops, e, &e->ed.scr);
    return true;
}

void edit_command(shell_t *sh, int argc, char **argv) {
    if (argc != 2 || !*argv[1]) {           // the file is one word (quoted, it may hold spaces)
        shell_printf(sh, "usage: edit <file>\n");
        return;
    }
    // The host first: what the text may take (text_limit()) is counted with its memory gone.
    fshost_t *h = fshost_new();
    // DMA target: embeds an fs_file_t, whose store holds FatFs's FIL (psram.md §3.2)
    edit_t *e = h ? heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(*e)) : NULL;
    if (!e) {
        shell_printf(sh, "edit: out of memory\n");
        fshost_discard(h);
        return;
    }
    if (!start(sh, e, argv[1], h)) {
        edit_release(e);
        fshost_discard(h);
    }
}
