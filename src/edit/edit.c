// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `edit <file>`: the editor on a file of the card. The file is read whole into RAM, edited
// there, and written back on Ctrl-S through a temporary file, so an interrupted save never leaves
// half a file under the real name.
//
// The editor itself is a view of the full-screen host (fsedit.c, which also sizes its memory);
// this is its client for files: the path, what a leftover <file>.~edit means, and the save.
// `edit` runs it as the host's first view.

#include "edit/edit.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "edit/editor.h"
#include "edit/fsedit.h"
#include "edit/fshost.h"
#include "files/files.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"

#define PATH_LEN        256
#define TMP_SUFFIX      ".~edit"
// Where a save goes while <file>.~edit holds text that nothing else does: the first free one of
// <file>.~save, <file>.~save2 ... <file>.~save9.
#define ALT_SUFFIX      ".~save"
#define ALT_MAX         9
#define TMP_LEN         (PATH_LEN + sizeof(ALT_SUFFIX) + 1)     // either, with the digit

// What a file saved here is to have: its mode, and for root its owner and group.
typedef struct {
    bool known;                     // not for a new file
    uint16_t mode, uid, gid;
} perm_t;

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
    // <file>.~edit holds text that was saved, or recovered, and isn't under the file's own name:
    // ours to replace, but only by newer text in one step. Otherwise a file of that name is
    // someone's, and stays (#539). Ours while it has this size and time.
    bool kept;
    uint64_t kept_size;
    fs_time_t kept_mtime;
    unsigned char alt_left;         // the .~save name (1-9) that a failed save left its text in,
    uint64_t alt_size;              // and what is ours there
    fs_time_t alt_mtime;
    perm_t perm;                    // as last seen, for a save that finds no file to take it from
    char alt[TMP_LEN];              // a save's second name, off the stack
} edit_t;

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

static void tmp_name(char *out, size_t cap, const char *path) {
    snprintf(out, cap, "%s" TMP_SUFFIX, path);
}

static void alt_name(char *out, size_t cap, const char *path, int n) {
    char digit[2] = {(char)(n > 1 ? '0' + n : '\0'), '\0'};
    snprintf(out, cap, "%s" ALT_SUFFIX "%s", path, digit);
}

// The text into `tmp`, a new file only: one of that name is someone's file, not a leftover (#539:
// FS_EXIST). A short write is FS_NOSPC: the card is full. Private while it is written: it takes
// the saved file's mode before the rename (fs_take_mode(), permissions.md §5). A file that didn't
// get all of the text is removed again.
static fs_err_t write_text(edit_t *e, const fs_cred_t *who, const char *tmp, const editor_t *ed,
                           char *buf, size_t cap) {
    fs_err_t err = fs_open(&e->file, who, tmp,
                           FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err != FS_OK)
        return err;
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
    if (err != FS_OK)
        fs_remove(who, tmp);
    return err;
}

// `from`, which holds a whole copy, renamed over `to` in one step. A card too full for that
// (a replace wants room for names) has `to` go first: `from` is the copy meanwhile.
static fs_err_t install(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err = fs_rename(who, from, to, FS_RENAME_REPLACE);
    if (err == FS_NOSPC && fs_remove(who, to) == FS_OK)
        err = fs_rename(who, from, to, 0);
    return err;
}

// FS_OK while the file at `path` has this size and time; FS_NOENT when it has gone or another is
// there; any other answer says nothing about it.
static fs_err_t same_file(const fs_cred_t *who, const char *path, uint64_t size, fs_time_t mtime) {
    uint64_t now_size = 0;
    fs_time_t now_mtime = { 0 };
    bool dir = false;
    fs_err_t err = stat_at(who, path, &dir, &now_size, &now_mtime);
    if (err == FS_OK && (dir || now_size != size || !fs_time_same(now_mtime, mtime)))
        err = FS_NOENT;
    return err;
}

// The mode and owner of the regular file at `path`; anything else there is no file to take them
// from, and an error. Not inlined: the fs_stat_t, as in stat_at().
static __attribute__((noinline)) fs_err_t perm_of(const fs_cred_t *who, const char *path,
                                                  perm_t *p) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err == FS_OK && st.kind != FS_KIND_FILE)
        err = st.kind == FS_KIND_DIR ? FS_ISDIR : FS_INVAL;
    if (err == FS_OK) {
        p->known = true;
        p->mode = (uint16_t)(st.mode & 0777u);
        p->uid = st.uid;
        p->gid = st.gid;
    }
    return err;
}

// The copy at `alt` given what the saved file is to have: from the file; with none there, from the
// .~edit that is ours; with neither, as last seen. A look that fails is an error, never a default.
// What is seen is remembered only of our own: not of a file on another card (`here` false).
static fs_err_t give_perm(edit_t *e, const fs_cred_t *who, const char *alt, const char *tmp,
                          bool here) {
    perm_t seen = { 0 };
    const char *from = e->path;
    fs_err_t err = perm_of(who, from, &seen);
    if (err == FS_NOENT && e->kept) {
        from = tmp;
        here = true;                // ours by its size and time (save())
        err = perm_of(who, from, &seen);
    }
    if (err == FS_OK && here)
        e->perm = seen;
    if (err == FS_OK || (err == FS_NOENT && !e->perm.known))
        return fs_take_mode(who, alt, err == FS_OK ? from : e->path, FS_MODE_FILE);
    if (err != FS_NOENT)
        return err;
    // The owner first, then the mode, as fs_take_mode() does.
    err = FS_OK;
    if (fs_cred_is_root(who) && (e->perm.uid || e->perm.gid))
        err = fs_set_owner(who, alt, e->perm.uid, e->perm.gid);
    if (err == FS_OK && e->perm.mode != FS_MODE_FILE_PRIVATE)
        err = fs_set_mode(who, alt, e->perm.mode);
    return err;
}

// The .~save that a failed save of ours left, older than what has just been written: removed
// while it is still that.
static void drop_alt(edit_t *e, const fs_cred_t *who) {
    if (!e->alt_left)
        return;
    alt_name(e->alt, sizeof(e->alt), e->path, e->alt_left);
    fs_err_t err = same_file(who, e->alt, e->alt_size, e->alt_mtime);
    if (err == FS_OK)
        err = fs_remove(who, e->alt);
    if (err == FS_OK || err == FS_NOENT)        // else after a later save
        e->alt_left = 0;
}

// Ctrl-S (fsedit.h). `buf`: the host's terminal buffer, free while a key is handled (nothing is
// drawn meanwhile).
//
// The text is written under a .~save name, renamed to <file>.~edit once whole, and that over the
// file: each in one step, so at every moment the last text saved is whole under one name or
// another, whatever fails and whenever the power goes, and a .~edit is never part of a text (which
// open_file() relies on). While <file>.~edit alone holds text (`kept`) it is replaced, never
// removed first; otherwise a file of that name is someone's, and stays (#539).
static void save(fshost_t *h, fsedit_t *v, void *arg, char *buf, size_t cap) {
    shell_t *sh = fshost_shell(h);
    edit_t *e = arg;
    editor_t *ed = fsedit_editor(v);
    char tmp[TMP_LEN];
    char msg[PATH_LEN + 96];    // whole: editor_message() cuts it on a character boundary (#886)
    tmp_name(tmp, sizeof(tmp), e->path);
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
    // The .~edit is ours only while it is as we left it: a card mounted again, or another one,
    // may hold anything under that name.
    uint64_t size;
    fs_time_t mtime;
    bool dir;
    if (e->kept) {
        fs_err_t ours = same_file(who, tmp, e->kept_size, e->kept_mtime);
        if (ours == FS_NOENT) {
            e->kept = false;
        } else if (ours != FS_OK) {
            files_release(hold);
            snprintf(msg, sizeof(msg), "not saved: %s", fs_strerror(ours));
            fsedit_saved(v, false, msg);
            return;
        }
    }
    fs_err_t err = FS_EXIST;
    int n = 0;
    while (err == FS_EXIST && n < ALT_MAX) {
        alt_name(e->alt, sizeof(e->alt), e->path, ++n);
        err = write_text(e, who, e->alt, ed, buf, cap);
    }
    const char *written = e->alt;
    files_note_change(sh, written);
    if (err == FS_OK && e->alt_left == n)    // that one had gone: its name is this save's
        e->alt_left = 0;
    uint64_t new_size = 0;                      // the copy just written, to know it again
    fs_time_t new_mtime = { 0 };
    if (err == FS_OK) {
        err = stat_at(who, written, &dir, &new_size, &new_mtime);
        if (err != FS_OK)
            fs_remove(who, written);            // never to be known as ours
    }
    if (err == FS_EXIST) {
        files_release(hold);
        snprintf(msg, sizeof(msg), "not saved: %s is in the way (move or remove it)",
                 path_basename(written));
        fsedit_saved(v, false, msg);
        return;
    }
    if (err == FS_OK) {
        // The file is replaced only when the copy has its mode (and for root its owner):
        // failing that, it stays.
        err = give_perm(e, who, written, tmp, now == e->card);
        if (err == FS_OK) {
            err = e->kept ? install(who, e->alt, tmp) : fs_rename(who, e->alt, tmp, 0);
            if (err == FS_EXIST) {              // someone's .~edit
                fs_remove(who, e->alt);
                files_release(hold);
                snprintf(msg, sizeof(msg), "not saved: %s is in the way (move or remove it)",
                         path_basename(tmp));
                fsedit_saved(v, false, msg);
                return;
            }
        }
        if (err == FS_OK) {
            written = tmp;
            err = install(who, tmp, e->path);
        }
        if (err != FS_OK) {
            // The text is safe under the temporary name. Still "modified": quitting warns, and
            // Ctrl-S tries again.
            if (written == tmp) {
                e->kept = true;
                e->kept_size = new_size;
                e->kept_mtime = new_mtime;
                drop_alt(e, who);
            } else {
                drop_alt(e, who);                   // an older one of ours; it writes e->alt
                e->alt_left = (unsigned char)n;
                e->alt_size = new_size;
                e->alt_mtime = new_mtime;
                alt_name(e->alt, sizeof(e->alt), e->path, n);
                // .~edit may have gone to make room for the copy that then didn't get its name.
                if (e->kept && stat_at(who, tmp, &dir, &size, &mtime) == FS_NOENT)
                    e->kept = false;
            }
            files_release(hold);
            snprintf(msg, sizeof(msg), "only saved as %s: %s", path_basename(written),
                     fs_strerror(err));
            fsedit_saved(v, false, msg);
            return;
        }
        e->kept = false;
        drop_alt(e, who);
    }
    files_release(hold);
    if (err == FS_OK) {
        e->card = now;                  // the file is on this card now
        (void)perm_of(who, e->path, &e->perm);
        remember(sh, e);                // the next save compares with this one
        snprintf(msg, sizeof(msg), "saved, %lu bytes", (unsigned long)editor_saved_len(ed));
    } else {
        snprintf(msg, sizeof(msg), "not saved: %s", fs_strerror(err));
    }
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
static bool stat_file(shell_t *sh, const char *path, bool quiet_missing, bool *exists, size_t *size) {
    bool dir = false;
    uint64_t fsize = 0;
    fs_time_t mtime;
    fs_err_t err = stat_at(files_cred(sh), path, &dir, &fsize, &mtime);
    *exists = err == FS_OK;
    *size = 0;
    if (err == FS_NOENT && quiet_missing)
        return true;                        // a new file
    if (err != FS_OK) {
        shell_eprintf(sh, "edit: %s: %s\n", path, fs_strerror(err));
        return false;
    }
    if (dir) {
        shell_eprintf(sh, "edit: %s: is a directory\n", path);
        return false;
    }
    // Sizes are 64 bits: compared before the narrowing, so 4 GB + n doesn't pass as n.
    if (fsize > (uint64_t)editor_max_text()) {
        shell_eprintf(sh, "edit: %s: too big to edit (%llu KB, %u KB at most)\n", path,
                      (unsigned long long)(fsize / 1024), (unsigned)(editor_max_text() / 1024));
        return false;
    }
    *size = (size_t)fsize;
    return true;
}

// Say why the editor has no room for the file. Not inlined: the words are in this frame only.
static __attribute__((noinline)) void refuse(shell_t *sh, const char *path,
                                            const fsedit_why_t *why) {
    char words[128];
    shell_eprintf(sh, "edit: %s: %s\n", path, fsedit_why_text(why, words, sizeof(words)));
}

// Open the editor on `size` bytes read from `path` (0 bytes and no path: a new file), straight
// into the editor's buffer. The status bar shows e->path whichever file the text came from, and
// so do the messages here. False after saying why: the view is the caller's to discard.
static bool read_file(shell_t *sh, edit_t *e, fsedit_t *v, const char *path, size_t size) {
    fsedit_why_t why;
    // The text in the pool but for a protected path (/sys, /var/conf, or a spelling
    // path_is_protected() doubts): those stay in SRAM (psram.md §3.3). The editor has no
    // save-as: the path it opened is the one it saves, so the choice holds for the session.
    char *fill = fsedit_open(v, e->path, size, 0, !path_is_protected(e->path), &why);
    if (!fill) {
        refuse(sh, e->path, &why);
        return false;
    }
    if (path) {
        size_t got = 0;
        fs_err_t err = fs_open(&e->file, files_cred(sh), path, FS_O_READ);
        if (err == FS_OK && fs_size(&e->file) != size) {    // grown since stat_file() (SFTP, HTTP)
            fs_close(&e->file);
            shell_eprintf(sh, "edit: %s: changed while opening, try again\n", path);
            return false;
        }
        if (err == FS_OK) {
            err = fs_read(&e->file, fill, size, &got);
            fs_close(&e->file);
        }
        if (err != FS_OK || got != size) {
            shell_eprintf(sh, "edit: %s: %s\n", path, err != FS_OK ? fs_strerror(err) : "short read");
            return false;
        }
    }
    fsedit_opened(v);
    return true;
}

// Open the file in the editor, ready to show. False after saying why: `e` and the view are the
// caller's to free.
static bool open_file(shell_t *sh, edit_t *e, fsedit_t *v, const char *file) {
    if (!path_resolve(sh->cwd, file, e->path, sizeof(e->path))) {
        shell_eprintf(sh, "path too long\n");
        return false;
    }
    if (strlen(e->path) + sizeof(TMP_SUFFIX) > PATH_LEN) {
        shell_eprintf(sh, "edit: path too long\n");
        return false;
    }
    bool exists;
    size_t size;
    if (!sdcard_mount(sh))
        return false;
    fs_err_t walk = asdir_dots(files_cred(sh), sh->cwd, file);
    if (walk != FS_OK) {
        shell_eprintf(sh, "edit: %s\n", fs_strerror(walk));
        return false;
    }
    if (!stat_file(sh, e->path, true, &exists, &size))
        return false;
    if (path_names_dir(file)) {             // `edit x/`: no file is opened or made by that name
        shell_eprintf(sh, "edit: %s\n", fs_strerror(exists ? FS_NOTDIR : FS_ISDIR));
        return false;
    }
    e->card = files_card();
    // A save interrupted (power lost) before its last rename leaves the text in <file>.~edit,
    // whole (save()): open that instead of an older file, or of none.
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
        ok = stat_file(sh, tmp, false, &tmp_exists, &size) && read_file(sh, e, v, tmp, size);
    } else {
        ok = read_file(sh, e, v, exists ? e->path : NULL, size);
    }
    if (!ok) {
        return false;
    }
    bool is_new = !exists && !recovered;
    editor_t *ed = fsedit_editor(v);
    remember(sh, e);                        // the file as opened (#539)
    if (recovered) {
        ed->modified = true;                // saving puts it under the real name
        e->kept = true;                     // the leftover holds the text until then
        e->kept_size = tsize;
        e->kept_mtime = tmtime;
    }
    // What a save gives the file, should it find none then. Private if the look fails.
    if (!is_new && perm_of(who, exists ? e->path : tmp, &e->perm) != FS_OK)
        e->perm = (perm_t){ .known = true, .mode = FS_MODE_FILE_PRIVATE };
    // A .~save newer than what opened: a save that never got its name. It stays; say so.
    bool newer_save = false;
    for (int n = 1; n <= ALT_MAX && !newer_save; n++) {
        uint64_t asize, osize;
        fs_time_t amtime, omtime;
        alt_name(e->alt, sizeof(e->alt), e->path, n);
        newer_save = file_now(who, e->alt, &asize, &amtime) &&
                     (!file_now(who, recovered ? tmp : e->path, &osize, &omtime) ||
                      fs_time_after(amtime, omtime));
    }
    if (newer_save) {
        char m[PATH_LEN + 96];
        snprintf(m, sizeof(m), "%s is newer than this and may hold more: look at it before "
                 "removing it", path_basename(e->alt));
        editor_message(ed, m);
    } else if (finished)
        editor_message(ed, "a finished save wasn't renamed: this is " TMP_SUFFIX
                       ", newer than the file; Ctrl-S installs it");
    else if (recovered)
        editor_message(ed, "recovered from an interrupted save (" TMP_SUFFIX
                       "): Ctrl-S saves it");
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
    // SRAM: small (two names and a handle) and wiped at the end (psram.md §3.3, §5)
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

void edit_command(shell_t *sh, int argc, char **argv) {
    if (argc != 2 || !*argv[1]) {           // the file is one word (quoted, it may hold spaces)
        shell_eprintf(sh, "usage: edit <file>\n");
        shell_job_misused(sh);
        return;
    }
    // Before the screen is touched: a pipe's reader would end the editor with the terminal still its.
    if (shell_output_piped(sh)) {
        shell_eprintf(sh, "edit: it needs the whole screen: not in a pipe or a script\n");
        shell_job_failed(sh);
        return;
    }
    // The host first: what the text may take (fsedit_open()) is counted with its memory gone.
    fshost_t *h = fshost_new();
    edit_t *e;
    fsedit_t *v;
    if (!h || !session_new(&e, &v)) {
        shell_eprintf(sh, "edit: out of memory\n");
        shell_job_failed(sh);
        fshost_discard(h);
        return;
    }
    if (open_file(sh, e, v, argv[1])) {
        fsedit_run(v, h, sh);
    } else {
        shell_job_failed(sh);
        session_drop(e, v);
        fshost_discard(h);
    }
}
