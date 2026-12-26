// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `edit <file>`: the editor on a file of the card. The file is read whole into RAM, edited
// there, and written back on Ctrl-S through a temporary file, so an interrupted save never leaves
// half a file under the real name.
//
// The editor itself is a view of the full-screen host (fsedit.c, which also sizes its memory);
// this is its client for files: the path, what a leftover <file>.~edit means, and the save.
// `edit` runs it as the host's first view; edit_file_show() opens the same editor over the view
// that is on top of a running host (a program that hands its user a file to edit), with the
// same code to open, save and close.

#include "edit/edit.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "edit/editor.h"
#include "edit/fsedit.h"
#include "edit/fshost.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"

#define PATH_LEN        256
#define TMP_SUFFIX      ".~edit"

// Where a refusal to open goes: the shell's output (`edit`), or, when the editor opens over
// another view, words for the caller (`words`, `cap` bytes) to show on its own bottom line:
// the shell's output is the screen then, and a line printed there would be drawn over.
typedef struct {
    shell_t *sh;
    char *words;                    // NULL: the shell's output
    size_t cap;
} say_t;

// The file side of one editor (the editor and its text are fsedit.c's).
typedef struct {
    char path[PATH_LEN];
    fs_file_t file;                 // the file read in, or <file>.~edit written
    files_card_t card;              // the card the file is on: opened from, or last saved to
    files_card_t warned;            // a save on this other card was refused once (#446)
    // The file as it was when opened or last saved (#539): a save first checks it is still so,
    // and asks once if not (changed over SFTP, from Lua, in another shell).
    bool known;                     // there was a file then
    uint64_t known_size;
    fs_time_t known_mtime;
    bool overwrite_ok;              // asked: Ctrl-S again saves over the change
    // <file>.~edit is ours to replace: left by this editor's own save, or the leftover this
    // session was opened from. Otherwise a file of that name is someone's, and stays (#539).
    bool tmp_ours;
} edit_t;

// The refusal's words, for the caller: the sentence `edit` prints, without its newline. A caller
// with nowhere to put them (no buffer) gets none.
static void put_words(const say_t *to, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put_words(const say_t *to, const char *fmt, ...) {
    if (!to->words || !to->cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(to->words, to->cap, fmt, ap);
    va_end(ap);
    size_t n = strlen(to->words);
    if (n && to->words[n - 1] == '\n')
        to->words[n - 1] = '\0';
}

#define REPORT(to, ...) \
    ((to)->words ? put_words((to), __VA_ARGS__) : shell_printf((to)->sh, __VA_ARGS__))

// The block back to the heap, zeroed first, as the editor's own are (fsedit.c).
static void edit_release(edit_t *e) {
    volatile unsigned char *v = (volatile unsigned char *)e;
    for (size_t n = sizeof(*e); n--;)
        *v++ = 0;
    heap_release(HEAP_EDIT, e);
}

// What is at `path` as `who` sees it: whether it is a directory, its size and modification time,
// or why not. The root is FS_INVAL, as FatFs's f_stat() answered it ("edit: /: invalid name").
// Not inlined: the fs_stat_t (296 bytes) is in this frame only, not in edit_command()'s.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  bool *dir, uint64_t *size, fs_time_t *mtime) {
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
static bool file_now(const fs_cred_t *who, const char *path, uint64_t *size, fs_time_t *mtime) {
    bool dir = false;
    return stat_at(who, path, &dir, size, mtime) == FS_OK && !dir;
}

static void remember(shell_t *sh, edit_t *e) {
    e->known = file_now(files_cred(sh), e->path, &e->known_size, &e->known_mtime);
    e->overwrite_ok = false;
}

// Changed since it was opened or saved: another size or time, or there now and not then (a
// file removed since doesn't count: saving puts it back). Times are the clock's, to
// the microsecond; a file sent over SFTP with its date has whole seconds, so there a rewrite of
// the same size and date isn't seen.
static bool changed_since(shell_t *sh, const edit_t *e) {
    uint64_t size = 0;
    fs_time_t mtime = { 0 };
    if (!file_now(files_cred(sh), e->path, &size, &mtime))
        return false;
    return !e->known || size != e->known_size || !fs_time_same(mtime, e->known_mtime);
}

// Ctrl-S (fsedit.h). `buf`: the host's terminal buffer, free while a key is handled (nothing is
// drawn meanwhile).
static void save(fshost_t *h, fsedit_t *v, void *arg, char *buf, size_t cap) {
    shell_t *sh = fshost_shell(h);
    edit_t *e = arg;
    editor_t *ed = fsedit_editor(v);
    char tmp[PATH_LEN + sizeof(TMP_SUFFIX)];
    char msg[PATH_LEN + 96];    // whole: editor_message() cuts it on a character boundary (#886)
    snprintf(tmp, sizeof(tmp), "%s%s", e->path, TMP_SUFFIX);
    files_note_change(sh, e->path);
    files_note_change(sh, tmp);
    if (!sdcard_mount(NULL)) {
        fsedit_saved(v, false, "not saved: no card");
        return;
    }
    // A card pulled and one put back since the file was opened (#446): the name may be another
    // card's file now. Say so once; Ctrl-S again on the same card saves onto it.
    files_card_t now = files_card();
    if (now != e->card && now != e->warned) {
        e->warned = now;
        fsedit_saved(v, false, "not saved: " FILES_CARD_CHANGED "; Ctrl-S again saves "
                                    "onto the card now in");
        return;
    }
    if (!e->overwrite_ok && changed_since(sh, e)) {
        e->overwrite_ok = true;
        fsedit_saved(v, false, "not saved: the file changed on the card since it was "
                                    "opened; Ctrl-S again saves over it");
        return;
    }
    const fs_cred_t *who = files_cred(sh);
    files_hold_t hold = files_hold();
    // A new file only: <file>.~edit that isn't ours is someone's file, not a leftover (#539).
    // A short write is FS_NOSPC: the card is full. Private while it is written: it takes the
    // saved file's mode before the rename (fs_take_mode(), permissions.md §5).
    const unsigned excl = FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE;
    fs_err_t err = fs_open(&e->file, who, tmp, excl);
    if (err == FS_EXIST && e->tmp_ours && fs_remove(who, tmp) == FS_OK)
        err = fs_open(&e->file, who, tmp, excl);
    if (err == FS_EXIST) {
        files_release(hold);
        snprintf(msg, sizeof(msg), "not saved: %s is in the way (move or remove it)",
                 path_basename(tmp));
        fsedit_saved(v, false, msg);
        return;
    }
    if (err == FS_OK) {
        size_t pos = 0, n;
        while (err == FS_OK && (n = editor_export(ed, &pos, buf, cap)) > 0) {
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
            // The old one is removed first, as FatFs couldn't rename over a file. If the rename
            // then fails, the text is safe under the temporary name. The old one goes only when
            // its mode (and for root its owner) was read and given to the new one: failing
            // that, it stays, and the text is under the temporary name, as after a failed rename.
            err = fs_take_mode(who, tmp, e->path, FS_MODE_FILE);
            fs_err_t ur = err == FS_OK ? fs_remove(who, e->path) : FS_OK;
            if (ur != FS_OK && ur != FS_NOENT) {
                fs_remove(who, tmp);
                err = ur;
            } else if (err != FS_OK || (err = fs_rename(who, tmp, e->path, 0)) != FS_OK) {
                // Still "modified": quitting warns, and Ctrl-S tries again.
                e->tmp_ours = true;
                files_release(hold);
                snprintf(msg, sizeof(msg), "only saved as %s: %s", path_basename(tmp),
                         fs_strerror(err));
                fsedit_saved(v, false, msg);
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
        snprintf(msg, sizeof(msg), "saved, %lu bytes", (unsigned long)editor_saved_len(ed));
    else
        snprintf(msg, sizeof(msg), "not saved: %s", fs_strerror(err));
    fsedit_saved(v, err == FS_OK, msg);
}

// The editor is gone (fsedit.h): its file side goes too.
static void closed(void *arg, int ended, bool cancelled) {
    (void)ended;
    (void)cancelled;
    edit_release(arg);
}

static const fsedit_client_t edit_client = {
    .save = save,
    .closed = closed,
};

// --- the command ---------------------------------------------------------------------------------

// Whether the file is there and can be edited, and its size. False after saying why; true with
// *exists false for a file that isn't there (if that's allowed).
static bool stat_file(const say_t *to, const char *path, bool quiet_missing, bool *exists, size_t *size) {
    bool dir = false;
    uint64_t fsize = 0;
    fs_time_t mtime;
    fs_err_t err = stat_at(files_cred(to->sh), path, &dir, &fsize, &mtime);
    *exists = err == FS_OK;
    *size = 0;
    if (err == FS_NOENT && quiet_missing)
        return true;                        // a new file
    if (err != FS_OK) {
        REPORT(to, "edit: %s: %s\n", path, fs_strerror(err));
        return false;
    }
    if (dir) {
        REPORT(to, "edit: %s: is a directory\n", path);
        return false;
    }
    // Sizes are 64 bits: compared before the narrowing, so 4 GB + n doesn't pass as n.
    if (fsize > (uint64_t)editor_max_text()) {
        REPORT(to, "edit: %s: too big to edit (%llu KB, %u KB at most)\n", path,
               (unsigned long long)(fsize / 1024), (unsigned)(editor_max_text() / 1024));
        return false;
    }
    *size = (size_t)fsize;
    return true;
}

// Say why the editor has no room for the file. Not inlined: the words are in this frame only.
static __attribute__((noinline)) void refuse(const say_t *to, const char *path,
                                            const fsedit_why_t *why) {
    char words[128];
    REPORT(to, "edit: %s: %s\n", path, fsedit_why_text(why, words, sizeof(words)));
}

// Open the editor on `size` bytes read from `path` (0 bytes and no path: a new file), straight
// into the editor's buffer. The status bar shows e->path whichever file the text came from, and
// so do the messages here. False after saying why: the view is the caller's to discard.
static bool read_file(const say_t *to, edit_t *e, fsedit_t *v, const char *path, size_t size) {
    fsedit_why_t why;
    // The text in the pool but for a protected path (/sys, /var/conf, or a spelling
    // path_is_protected() doubts): those stay in SRAM (psram.md §3.3). The editor has no
    // save-as: the path it opened is the one it saves, so the choice holds for the session.
    char *fill = fsedit_open(v, e->path, size, 0, !path_is_protected(e->path), &why);
    if (!fill) {
        refuse(to, e->path, &why);
        return false;
    }
    if (path) {
        size_t got = 0;
        fs_err_t err = fs_open(&e->file, files_cred(to->sh), path, FS_O_READ);
        if (err == FS_OK && fs_size(&e->file) != size) {    // grown since stat_file() (SFTP, HTTP)
            fs_close(&e->file);
            REPORT(to, "edit: %s: changed while opening, try again\n", path);
            return false;
        }
        if (err == FS_OK) {
            err = fs_read(&e->file, fill, size, &got);
            fs_close(&e->file);
        }
        if (err != FS_OK || got != size) {
            REPORT(to, "edit: %s: %s\n", path, err != FS_OK ? fs_strerror(err) : "short read");
            return false;
        }
    }
    fsedit_opened(v);
    return true;
}

// Open the file in the editor, ready to show: what `edit` and edit_file_show() share. False after
// saying why (to `to`): `e` and the view are the caller's to free.
static bool open_file(const say_t *to, edit_t *e, fsedit_t *v, const char *file) {
    shell_t *sh = to->sh;
    if (!path_resolve(sh->cwd, file, e->path, sizeof(e->path))) {
        REPORT(to, "path too long\n");
        return false;
    }
    if (strlen(e->path) + sizeof(TMP_SUFFIX) > PATH_LEN) {
        REPORT(to, "edit: path too long\n");
        return false;
    }
    bool exists;
    size_t size;
    // Over another view the shell is the screen: a card that won't mount is said in the words
    // below (and in the log), not on its output.
    if (!sdcard_mount(to->words ? NULL : sh)) {
        if (to->words)
            put_words(to, "edit: no card");
        return false;
    }
    if (!stat_file(to, e->path, true, &exists, &size))
        return false;
    e->card = files_card();
    // A save interrupted (power lost) between removing the old file and renaming the new one
    // leaves the text only in <file>.~edit: open that instead of an empty file. If the first
    // save of a new file was interrupted while writing, it's partial: the message says so.
    char tmp[PATH_LEN + sizeof(TMP_SUFFIX)];
    snprintf(tmp, sizeof(tmp), "%s%s", e->path, TMP_SUFFIX);
    const fs_cred_t *who = files_cred(sh);
    uint64_t tsize;
    fs_time_t tmtime;
    bool tmp_left = file_now(who, tmp, &tsize, &tmtime);
    bool recovered = tmp_left && !exists;
    // Both there, the .~edit newer: a finished save whose rename was cut short (the old file
    // still in place). Open the newer text; Ctrl-S installs it (#539).
    bool finished = false;
    if (tmp_left && exists) {
        uint64_t osize;
        fs_time_t omtime;
        if (file_now(who, e->path, &osize, &omtime) && fs_time_after(tmtime, omtime))
            finished = recovered = true;
    }
    bool ok;
    if (recovered) {
        bool tmp_exists;
        ok = stat_file(to, tmp, false, &tmp_exists, &size) && read_file(to, e, v, tmp, size);
    } else {
        ok = read_file(to, e, v, exists ? e->path : NULL, size);
    }
    if (!ok) {
        return false;
    }
    bool is_new = !exists && !recovered;
    editor_t *ed = fsedit_editor(v);
    remember(sh, e);                        // the file as opened (#539)
    if (recovered) {
        ed->modified = true;                // saving puts it under the real name
        e->tmp_ours = true;                 // and replaces the leftover
    }
    if (finished)
        editor_message(ed, "a finished save wasn't renamed: this is " TMP_SUFFIX
                       ", newer than the file; Ctrl-S installs it");
    else if (recovered)
        editor_message(ed, "recovered from an interrupted save (" TMP_SUFFIX
                       "), may be incomplete: Ctrl-S saves it");
    else if (tmp_left)
        editor_message(ed, TMP_SUFFIX " is beside it (an interrupted save, or a file of that "
                       "name): saving needs it moved or removed");
    else if (is_new)
        editor_message(ed, "new file; Ctrl-S save, Ctrl-Q quit, Ctrl-F find, Ctrl-R replace, "
                               "Ctrl-L redraw");
    return true;
}

// The file side and the view of one editor, the state zeroed. False, with nothing left, if
// memory is short.
static bool session_new(edit_t **e, fsedit_t **v) {
    // SRAM: small (376 bytes: the path and a handle) and wiped at the end (psram.md §3.3, §5)
    *e = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(**e));
    *v = *e ? fsedit_new(&edit_client, *e) : NULL;
    if (*e && !*v)
        edit_release(*e);
    return *v != NULL;
}

// A session that never ran: the view and the file side given back.
static void session_drop(edit_t *e, fsedit_t *v) {
    fsedit_discard(v);
    edit_release(e);
}

bool edit_file_show(fshost_t *h, const char *path, char *why, size_t cap) {
    say_t to = {.sh = fshost_shell(h), .words = why, .cap = cap};
    edit_t *e;
    fsedit_t *v;
    // Before anything is allocated or read: a full stack is refused without touching the card.
    if (fshost_depth(h) >= FSHOST_DEPTH) {
        put_words(&to, "edit: can't open another view: too many open");
        return false;
    }
    if (!session_new(&e, &v)) {
        put_words(&to, "edit: out of memory");
        return false;
    }
    if (!open_file(&to, e, v, path)) {
        session_drop(e, v);
        return false;
    }
    fsedit_show(v, h);                      // there is room: the stack was checked above
    return true;
}

void edit_command(shell_t *sh, int argc, char **argv) {
    if (argc != 2 || !*argv[1]) {           // the file is one word (quoted, it may hold spaces)
        shell_printf(sh, "usage: edit <file>\n");
        return;
    }
    // The host first: what the text may take (fsedit_open()) is counted with its memory gone.
    fshost_t *h = fshost_new();
    edit_t *e;
    fsedit_t *v;
    if (!h || !session_new(&e, &v)) {
        shell_printf(sh, "edit: out of memory\n");
        fshost_discard(h);
        return;
    }
    say_t to = {.sh = sh};
    if (open_file(&to, e, v, argv[1])) {
        fsedit_run(v, h, sh);
    } else {
        session_drop(e, v);
        fshost_discard(h);
    }
}
