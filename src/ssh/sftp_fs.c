// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File functions for wolfSSH's SFTP server on the SD card, through the file layer (src/fs) as the
// credential of the session being served (docs/design/users.md §7, ext4.md §4.1). Compared with wolfSSH's FatFs port: reads and
// writes go to the requested offset, "create" doesn't fail on an existing file, open files are
// allocated as needed (and count as busy for `sd format`/`sd unmount`), and a file being written
// is synced about once a second (files_sync_if_due()), so `ls -l` shows an upload's progress and a
// reset loses at most the last second of it. Every call is tested by the layer with that
// credential, against owners and modes (permissions.md §4).

#include "ssh/sftp_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/samepath.h"
#include "fs/fs.h"
#include "shell/shell.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/error.h>              // WS_PERMISSIONS

// --- whose files these are (docs/design/users.md §7) --------------------------------------------

// wolfSSH's file calls carry no session. The SSH server (sshd.c) names the session it is
// serving around each SFTP step (it serves one at a time, from the main loop), and every call
// below is that session's user's: files_cred_of(uid), the credential of a user with no
// shell. The server says in the same call whether the session's login is still valid (the key
// still listed for its user), checked at the start of the step, so a step is never served for a
// login that was never or is no longer good: its calls all fail. With no session named (a test,
// or a call from outside a step) the calls take the unprivileged credential, as before.
static bool serving;
static bool serving_valid;
static uint16_t serving_uid;

void sftp_fs_serving(uint16_t uid, bool login_valid) {
    serving = true;
    serving_valid = login_valid;
    serving_uid = uid;
}

void sftp_fs_serving_end(void) {
    serving = false;
}

static sftp_fs_change_fn change_hook;

void sftp_fs_set_change_hook(sftp_fs_change_fn fn) {
    change_hook = fn;
}

// What a root session changed in a protected path is reported, once the change was made, as the
// shell records it (users.md §8.4, permissions.md §7): a list of what to record, no longer a rule;
// whether a user may change the path is the layer's own test, and a user's change there, if
// modes ever let it through, is no record of root's.
static void changed(const char *what, const char *path, const char *to) {
    if (change_hook && serving && serving_valid && shell_user_is_root(serving_uid) &&
        path_is_protected(path))
        change_hook(what, path, to);
}

// A rename is a change of both its ends: of the protected one, or of either when both are. The
// record names the protected end first (a long record is cut at its end, sshd.c's
// record_change()): "renamed into <to> from <from>" when the destination is protected,
// "renamed <from> to <to>" when only the source is.
static void renamed(const char *from, const char *to) {
    if (path_is_protected(to))
        changed("renamed into", to, from);
    else
        changed("renamed", from, to);
}

// A change only root makes outside the protected paths too (users.md §8.4, permissions.md §10):
// a change of owner, a mode set on a file that isn't root's. `to` says what it became.
static void recorded(const char *what, const char *path, const char *to) {
    if (change_hook && serving && serving_valid && shell_user_is_root(serving_uid))
        change_hook(what, path, to);
}

const fs_cred_t *sftp_fs_cred(void) {
    if (!serving)
        return &FS_USER;
    return serving_valid ? files_cred_of(serving_uid) : NULL;
}

// Whether a session that may be served is being served (sftp_fs_cred() is not NULL). What it may
// change is the file layer's test of owners and modes, with its credential (permissions.md §4).
static bool served(void) {
    return sftp_fs_cred() != NULL;
}

// sftp_fs.h's open flags are FatFs's FA_* values, as wolfSSH's FatFs port passed them; these are
// their bits by FatFs's names, which sftp_fs.h's flags combine.
#define BIT_CREATE_NEW    0x04          // FA_CREATE_NEW: in CREAT
#define BIT_CREATE_ALWAYS 0x08          // FA_CREATE_ALWAYS: TRUNC
#define BIT_OPEN_ALWAYS   0x10          // FA_OPEN_ALWAYS: in CREAT, and in APPEND
_Static_assert(SFTP_FS_CREAT == (BIT_CREATE_NEW | BIT_OPEN_ALWAYS), "SFTP_FS_CREAT");
_Static_assert(SFTP_FS_TRUNC == BIT_CREATE_ALWAYS && (SFTP_FS_APPEND & BIT_OPEN_ALWAYS) != 0,
               "SFTP_FS_TRUNC, _APPEND");
_Static_assert(!(SFTP_FS_EXCL & (SFTP_FS_READ | SFTP_FS_WRITE | SFTP_FS_CREAT | SFTP_FS_TRUNC |
                                 SFTP_FS_APPEND)), "SFTP_FS_EXCL");
// READ and WRITE go to the layer as they are (layer_flags()).
_Static_assert(SFTP_FS_READ == FS_O_READ && SFTP_FS_WRITE == FS_O_WRITE,
               "SFTP_FS_READ, _WRITE are FS_O_READ, _WRITE");

#define SFTP_MAX_OPEN 10        // across all SFTP sessions (FS_TABLE_ENTRIES: 16 files in all)
// Directory handles hold one of the layer's handle records too (FS_HANDLES, fs.h), and count in
// the same SFTP_MAX_OPEN with the files. A client can't fill it with listings: at most this many
// in all, and per session.
#define SFTP_MAX_DIRS 6
// The last of each are for root's sessions (permissions.md §11): ordinary users' get the others,
// first come, first served, so that they can't keep root's `ls`, `get` and `put` out.
#define SFTP_ROOT_OPEN 2
#define SFTP_ROOT_DIRS 2
#define SFTP_MAX_DIRS_SESSION 2

// The open files: one heap block each (the layer's fs_file_t), from the open to the close. A layer
// handle must not move while it is open, and a block doesn't.
static fs_file_t *open_files[SFTP_MAX_OPEN];
// When each handle was opened or last synced (files_sync_if_due()). Set at every open: a
// read-only handle never reaches the sync (its write fails), so setting it costs nothing but
// spares open() a branch. Parallel arrays keep the heap blocks the layer's size.
static uint64_t synced_at[SFTP_MAX_OPEN];
// Each file's size when last seen with its card in (size_of()).
static uint64_t sizes[SFTP_MAX_OPEN];
static files_hold_t holds[SFTP_MAX_OPEN];     // files_hold()'s, per handle
static bool appending[SFTP_MAX_OPEN];         // opened with APPEND: every write goes at the end
// The path each handle was opened with: FSETSTAT's checks and fs_set_times() take a path (#676).
static char *paths[SFTP_MAX_OPEN];
// The session each open directory handle belongs to (NULL: free).
static const void *dir_session[SFTP_MAX_DIRS];

static int files_open(void) {
    int n = 0;
    for (int fd = 0; fd < SFTP_MAX_OPEN; fd++)
        n += open_files[fd] != NULL;
    return n;
}

static int dirs_open(const void *session) {
    int n = 0;
    for (int i = 0; i < SFTP_MAX_DIRS; i++)
        n += dir_session[i] && (!session || dir_session[i] == session);
    return n;
}

// Whether the session being served may open one more handle of either kind, or a directory.
static bool served_root(void) {
    const fs_cred_t *who = sftp_fs_cred();
    return who && fs_cred_is_root(who);
}

static bool open_room(void) {
    return files_open() + dirs_open(NULL) < SFTP_MAX_OPEN - (served_root() ? 0 : SFTP_ROOT_OPEN);
}

static bool dir_room(void) {
    return open_room() && dirs_open(NULL) < SFTP_MAX_DIRS - (served_root() ? 0 : SFTP_ROOT_DIRS);
}

// wolfSSH passes FA_* bits built from the SFTP open flags: READ/WRITE, CREAT = FA_CREATE_NEW |
// FA_OPEN_ALWAYS, TRUNC = FA_CREATE_ALWAYS, APPEND = FA_OPEN_APPEND, and EXCL = SFTP_FS_EXCL
// (sftp_wolf.c; wolfSSH's port maps it to 0, so it was lost: #521, audit F118). Turn them into
// the layer's flags for one open mode, the one FatFs would have taken:
// FA_CREATE_NEW on its own (CREATE with EXCL) would fail for a file that exists, which is just
// what CREAT with EXCL asks for. EXCL without CREAT (FA_CREATE_NEW)
// means nothing, as with O_EXCL: it would otherwise create a file on a read-only open, past the
// write check. APPEND holds FA_OPEN_ALWAYS's bit, so it creates a missing file, as it did.
static unsigned layer_flags(int flags) {
    unsigned fl = (unsigned)flags & (SFTP_FS_READ | SFTP_FS_WRITE);
    if ((flags & SFTP_FS_EXCL) && (flags & BIT_CREATE_NEW))
        fl |= FS_O_CREATE | FS_O_EXCL;          // FA_CREATE_NEW: create; fail if it exists
    else if ((flags & SFTP_FS_APPEND) == SFTP_FS_APPEND)
        fl |= FS_O_CREATE | FS_O_APPEND;        // FA_OPEN_APPEND
    else if (flags & BIT_CREATE_ALWAYS)
        fl |= FS_O_CREATE | FS_O_TRUNC;         // FA_CREATE_ALWAYS: truncate (and create)
    else if (flags & BIT_OPEN_ALWAYS)
        fl |= FS_O_CREATE;                      // FA_OPEN_ALWAYS: create if missing
    return fl;
}

static int entry_kind(const char *path);
static bool no_entry(const char *path);

// A file the open makes: private first, then the client's mode under the mask (permissions.md
// §3: made private and widened, never made wide and narrowed). Only the bits of 0777.
static void give_mode(const char *path, unsigned mode) {
    mode &= 0777 & ~FS_UMASK;
    if (mode != FS_MODE_FILE_PRIVATE)
        fs_set_mode(sftp_fs_cred(), path, mode);
}

// What the layer refuses for want of a right (permissions.md §4): the caller's owner, group and
// others bits, or a file to run that isn't marked. Reported to the client as "permission denied"
// (WS_PERMISSIONS, which wolfSSH's handlers turn into SSH_FX_PERMISSION_DENIED), where any other
// failure is "no such file" or a plain failure.
bool sftp_fs_refused(fs_err_t err) {
    return err == FS_ACCES || err == FS_NOEXEC;
}

int sftp_fs_open(const char *path, int flags) {
    return sftp_fs_open_mode(path, flags, FS_MODE_FILE);
}

int sftp_fs_open_mode(const char *path, int flags, unsigned mode) {
    if (!(flags & (SFTP_FS_READ | SFTP_FS_WRITE)))
        return -1;
    unsigned fl = layer_flags(flags);
    const fs_cred_t *who = sftp_fs_cred();
    if (!who)
        return -1;
    if (!open_room())
        return -1;                  // too many open handles
    for (int fd = 0; fd < SFTP_MAX_OPEN; fd++) {
        if (open_files[fd])
            continue;
        // Small (80 B): stays in SRAM, not worth the pool (psram.md §5); HEAP_NET is never bulk
        fs_file_t *f = heap_alloc_in(HEAP_NET, HEAP_FAST, sizeof(fs_file_t));
        char *p = heap_alloc(HEAP_NET, strlen(path) + 1);
        // Whether the open makes the file: then it takes the client's mode. Only a name that is
        // known not to be there: a look that failed otherwise could re-mode a file that is.
        bool makes = (fl & FS_O_CREATE) && no_entry(path);
        if (makes)
            fl |= FS_O_PRIVATE;
        fs_err_t err = f && p ? fs_open(f, who, path, fl) : FS_NOMEM;
        if (err != FS_OK) {
            heap_release(HEAP_NET, f);
            heap_release(HEAP_NET, p);
            return sftp_fs_refused(err) ? WS_PERMISSIONS : -1;
        }
        strcpy(p, path);
        if (makes)
            give_mode(path, mode);
        open_files[fd] = f;
        paths[fd] = p;
        appending[fd] = (fl & FS_O_APPEND) != 0;
        synced_at[fd] = time_us_64();
        sizes[fd] = fs_size(f);
        holds[fd] = files_hold();
        if (fl & (FS_O_WRITE | FS_O_CREATE))
            changed("opened to write", path, NULL);
        return fd;
    }
    return -1;                      // too many open files
}

static fs_file_t *get(int fd) {
    return (fd >= 0 && fd < SFTP_MAX_OPEN) ? open_files[fd] : NULL;
}

// The file's size as FatFs's f_size() gave it: the FIL's own field, which a handle kept after
// its card was gone (pulled, or another put in), where the layer's fs_size() gives 0 for such a
// handle. So it is taken while the handle's card is in (fs_file_id() says FS_STALE otherwise, and
// costs no card access) and kept, and a read past it on a stale handle answers the end of the
// file, as before, where one short of it fails. Taken again after every call that may change it.
static uint64_t size_of(int fd) {
    fs_id_t id;
    if (fs_file_id(open_files[fd], &id) == FS_OK)
        sizes[fd] = fs_size(open_files[fd]);
    return sizes[fd];
}

// SFTP offsets are 64-bit: ofst[0] is the low word, ofst[1] the high one. The layer's sizes are
// 64-bit too, so every offset is one.
static uint64_t offset_of(const unsigned int *ofst) {
    return (uint64_t)ofst[0] | (uint64_t)ofst[1] << 32;
}

// Positioned exactly there: FatFs's seek stopped short of the request when it ran out of
// clusters on a full card, and the write would land elsewhere (#521, audit F115); still checked.
static bool seek(fs_file_t *f, uint64_t pos) {
    return fs_tell(f) == pos || (fs_seek(f, pos) == FS_OK && fs_tell(f) == pos);
}

int sftp_fs_pread(int fd, unsigned char *buf, int len, const unsigned int *offset) {
    fs_file_t *f = get(fd);
    size_t n;
    if (!f || len < 0 || !sftp_fs_cred())
        return -1;                  // (an open handle of a session that may not be served too)
    uint64_t pos = offset_of(offset);
    // At or past the end: nothing, and no seek, which on a handle open for writing as well
    // would extend the file (#521, audit F114).
    // But a file taken from its reader (FS_REVOKED) may be shorter now, or gone: that is a failure,
    // not its end, or the client would keep what it has as the whole file.
    if (pos >= size_of(fd))
        return fs_read(f, buf, 0, &n) == FS_REVOKED ? -1 : 0;
    if (!seek(f, pos) || fs_read(f, buf, (size_t)len, &n) != FS_OK)
        return -1;
    return (int)n;
}

// Zeros from the end of the file up to pos (a gap a write leaves): true if all were written. In
// large pieces that end on the card's blocks: the whole gap is one request's, so one pass of the
// main loop's, and small ones take the card many times as long. A short gap needs no memory.
#define GAP_PIECE (32u * 1024)          // the most bytes a write
#define GAP_PIECE_MIN (8u * 1024)       // the least, when memory is short
#define GAP_SHORT (64u * 1024)          // with less than that: up to here in 512-byte writes
#define GAP_ALIGN 4096u

static bool fill_gap(fs_file_t *f, uint64_t size, uint64_t pos) {
    static const uint8_t few[512];
    if (pos - size > SFTP_FS_GAP_MAX || !seek(f, size))
        return false;
    size_t piece = sizeof(few), align = sizeof(few);
    uint8_t *mem = NULL;
    for (size_t p = GAP_PIECE; pos - size > sizeof(few) && !mem && p >= GAP_PIECE_MIN; p /= 2) {
        size_t need = pos - size < p ? (size_t)(pos - size) : p;
        mem = heap_alloc_reserved_in(HEAP_FILES, FS_HEAP_FILES, need);
        if (mem) {
            memset(mem, 0, need);
            piece = p;
            align = GAP_ALIGN;
        }
    }
    if (!mem && pos - size > GAP_SHORT)
        return false;
    bool ok = true;
    while (ok && fs_tell(f) < pos) {
        uint64_t left = pos - fs_tell(f);
        size_t want = piece - (size_t)(fs_tell(f) % align), n;
        if (left < want)
            want = (size_t)left;
        ok = fs_write(f, mem ? mem : few, want, &n) == FS_OK && n == want;
    }
    heap_release(HEAP_FILES, mem);
    return ok;
}

// A write the card took only part of says FS_NOSPC with what it took, which is the count wolfsftp.c
// gets, as it got f_write()'s short count: it answers it as it did.
static int write_at(int fd, const unsigned char *buf, int len, const unsigned int *offset) {
    fs_file_t *f = open_files[fd];
    size_t n;
    uint64_t pos = offset_of(offset), size = size_of(fd);
    // APPEND: at the end, whatever offset the client sends (wolfsftp.c always passes one: the
    // port has no plain write; #521, audit F117).
    if (appending[fd])
        pos = size;
    else if (pos > size && !fill_gap(f, size, pos))
        return -1;
    if (!seek(f, pos))
        return -1;
    fs_err_t err = fs_write(f, buf, (size_t)len, &n);
    // Then, if bytes landed, a sync when the last one is a second old; its failure is the
    // write's. wolfsftp.c calls this once per SFTP write request (again only after a short write).
    if ((err != FS_OK && err != FS_NOSPC) ||
        (n && files_sync_if_due(f, &synced_at[fd]) != FS_OK))
        return -1;
    return (int)n;
}

int sftp_fs_pwrite(int fd, const unsigned char *buf, int len, const unsigned int *offset) {
    if (!get(fd) || len < 0 || !sftp_fs_cred())
        return -1;
    int r = write_at(fd, buf, len, offset);
    size_of(fd);                    // what the write made of it, failed or not
    return r;
}

#define KIND_REFUSED (-2)       // entry_kind(): the layer refused the look for want of a right

// What FatFs's f_stat() said of `path`: -1 for no entry, else whether it is a directory. f_stat()
// couldn't stat a directory named by itself (the root, a path ending in "." or ".."): the layer
// answers those, unnamed, and they count as no entry here, as they did. Not inlined: the
// fs_stat_t (296 bytes) is on the stack only while it runs (as stage.c's kind_at()).
static __attribute__((noinline)) int entry_kind(const char *path) {
    fs_stat_t st;
    const fs_cred_t *who = sftp_fs_cred();
    if (!who)
        return -1;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return sftp_fs_refused(err) ? KIND_REFUSED : -1;
    if (!st.name[0])
        return -1;
    return st.kind == FS_KIND_DIR;
}

// The layer says there is nothing at `path` (FS_NOENT, FS_NOPATH): never for a look that failed
// for another reason. Not inlined, as entry_kind().
static __attribute__((noinline)) bool no_entry(const char *path) {
    fs_stat_t st;
    const fs_cred_t *who = sftp_fs_cred();
    fs_err_t err = who ? fs_stat(who, path, &st) : FS_ACCES;
    return err == FS_NOENT || err == FS_NOPATH;
}

// The rest return what the callers in wolfsftp.c test for: remove and rename fail on < 0;
// mkdir and rmdir on != 0, with WS_PERMISSIONS reported to the client as "permission denied".
// (wolfSSH's FatFs port returned FatFs codes, which are > 0 on failure, so a failed remove or
// rename was reported as done.) REMOVE must not take a directory nor RMDIR a file, where the
// layer's fs_remove() takes either (#521, audit F119).

int sftp_fs_remove(const char *path) {
    if (!served())
        return -1;
    int kind = entry_kind(path);
    if (kind != 0)
        return kind == KIND_REFUSED ? WS_PERMISSIONS : -1;
    fs_err_t err = fs_remove(sftp_fs_cred(), path);
    if (err != FS_OK)
        return sftp_fs_refused(err) ? WS_PERMISSIONS : -1;
    changed("removed", path, NULL);
    return 0;
}

int sftp_fs_rename(const char *from, const char *to) {
    if (!served())
        return -1;
    // A directory moved into itself would be lost (#492). Onto itself: the card's rename does
    // nothing, as rename(2).
    samepath_t same = samepath_move(sftp_fs_cred(), from, to);
    if (same == SAMEPATH_INSIDE || same == SAMEPATH_TOO_LONG)
        return -1;
    fs_err_t err = fs_rename(sftp_fs_cred(), from, to, 0);
    if (err != FS_OK)
        return sftp_fs_refused(err) ? WS_PERMISSIONS : -1;
    renamed(from, to);
    return 0;
}

int sftp_fs_mkdir(const char *path) {
    return sftp_fs_mkdir_mode(path, FS_MODE_DIR);
}

int sftp_fs_mkdir_mode(const char *path, unsigned mode) {
    if (!served())
        return WS_PERMISSIONS;
    fs_err_t made = fs_mkdir_flags(sftp_fs_cred(), path, FS_O_PRIVATE);
    if (made != FS_OK)
        return sftp_fs_refused(made) ? WS_PERMISSIONS : -1;
    mode &= 01777 & ~FS_UMASK;          // the sticky bit too, as Unix's mkdir()
    if (mode != FS_MODE_DIR_PRIVATE)
        fs_set_mode(sftp_fs_cred(), path, mode);
    changed("made directory", path, NULL);
    return 0;
}

int sftp_fs_rmdir(const char *path) {
    if (!served())
        return WS_PERMISSIONS;
    int kind = entry_kind(path);
    if (kind != 1)
        return kind == KIND_REFUSED ? WS_PERMISSIONS : -1;
    fs_err_t gone = fs_remove(sftp_fs_cred(), path);
    if (gone != FS_OK)
        return sftp_fs_refused(gone) ? WS_PERMISSIONS : -1;
    changed("removed directory", path, NULL);
    return 0;
}

int sftp_fs_close(int fd) {
    fs_file_t *f = get(fd);
    if (!f)
        return -1;
    fs_err_t err = fs_close(f);
    heap_release(HEAP_NET, f);
    heap_release(HEAP_NET, paths[fd]);
    open_files[fd] = NULL;
    paths[fd] = NULL;
    files_release(holds[fd]);
    return err == FS_OK ? 0 : -1;
}

bool sftp_fs_dirs_full(const void *session) {
    return !session || dirs_open(session) >= SFTP_MAX_DIRS_SESSION || !dir_room();
}

int sftp_fs_opendir(fs_dir_t *dir, const char *path, const void *session) {
    if (sftp_fs_dirs_full(session))
        return -1;
    for (int i = 0; i < SFTP_MAX_DIRS; i++) {
        if (dir_session[i])
            continue;
        // The session's cred (users.md §7); a listing needs read and execute on the directory (§4).
        const fs_cred_t *who = sftp_fs_cred();
        if (!who)
            return -1;
        fs_err_t err = fs_opendir(dir, who, path);
        if (err != FS_OK)
            return sftp_fs_refused(err) ? WS_PERMISSIONS : -1;
        dir_session[i] = session;
        return 0;
    }
    return -1;                      // SFTP_MAX_DIRS open
}

int sftp_fs_stat(const char *path, fs_stat_t *st) {
    const fs_cred_t *who = sftp_fs_cred();      // the session being served
    if (!who)
        return -1;
    fs_err_t err = fs_stat(who, path, st);
    return err == FS_OK ? 0 : sftp_fs_refused(err) ? WS_PERMISSIONS : -1;
}

int sftp_fs_fstat(int fd, fs_stat_t *st) {
    fs_file_t *f = get(fd);
    return f && sftp_fs_cred() && fs_fstat(f, st) == FS_OK ? 0 : -1;
}

int sftp_fs_closedir(fs_dir_t *dir, const void *session) {
    for (int i = 0; i < SFTP_MAX_DIRS; i++) {
        if (dir_session[i] == session) {
            dir_session[i] = NULL;
            break;
        }
    }
    return fs_closedir(dir) == FS_OK ? 0 : -1;
}

int sftp_fs_dirs_open(void) {
    return dirs_open(NULL);
}

// --- SETSTAT and FSETSTAT (#676) ---------------------------------------------------------------

// The path may be changed and is an entry (entry_kind(): the root is refused too).
static bool changeable(const char *path) {
    return path && served() && entry_kind(path) >= 0;
}

int sftp_fs_setstat_check(const char *path) {
    return changeable(path) ? 0 : -1;
}

// SFTP's one stat buffer, 296 bytes off the stack: it runs on core 0, one request at a time. Not
// the file layer's own: a caller reads it after a call into the layer (sftp_fs_chmod()).
static fs_stat_t scratch;

fs_stat_t *sftp_fs_scratch(void) {
    return &scratch;
}

// The path of an open file, if it still names that file; NULL if not. A file open to read can be
// renamed, and another put in its place, which the client doesn't mean.
static const char *path_of(int fd) {
    const fs_cred_t *who = sftp_fs_cred();
    fs_file_t *f = get(fd);
    fs_id_t id;
    if (!f || !who || fs_file_id(f, &id) != FS_OK || fs_stat(who, paths[fd], &scratch) != FS_OK)
        return NULL;
    return scratch.id.ino == id.ino && scratch.id.gen == id.gen ? paths[fd] : NULL;
}

int sftp_fs_fsetstat_check(int fd) {
    return changeable(path_of(fd)) ? 0 : -1;
}

// A client's chmod: the owner's and root's (fs_set_mode() says FS_ACCES to anyone else).
int sftp_fs_chmod(const char *path, unsigned mode) {
    const fs_cred_t *who = sftp_fs_cred();
    if (!changeable(path) || fs_stat(who, path, &scratch) != FS_OK)
        return -1;
    if (fs_set_mode(who, path, mode & 07777) != FS_OK)
        return -1;
    if (scratch.uid != 0 || path_is_protected(path)) {   // as the shell's chmod (files/modes.c)
        char m[8];
        snprintf(m, sizeof m, "%o", mode & 07777);
        recorded("set the mode of", path, m);
    }
    return 0;
}

int sftp_fs_fchmod(int fd, unsigned mode) {
    return sftp_fs_chmod(path_of(fd), mode);
}

// A client's chown: root's alone. The owner and group the file has already are no change, and
// pass for anyone (a client that sends them back with every SETSTAT).
int sftp_fs_chown(const char *path, uint32_t uid, uint32_t gid) {
    const fs_cred_t *who = sftp_fs_cred();
    if (!changeable(path) || fs_stat(who, path, &scratch) != FS_OK)
        return -1;
    if (uid == scratch.uid && gid == scratch.gid)
        return 0;
    if (uid > UINT16_MAX || gid > UINT16_MAX || !fs_cred_is_root(who) ||
        fs_set_owner(who, path, (uint16_t)uid, (uint16_t)gid) != FS_OK)
        return -1;
    char to[24];
    snprintf(to, sizeof to, "%u:%u", (unsigned)uid, (unsigned)gid);
    recorded("set the owner of", path, to);
    return 0;
}

int sftp_fs_fchown(int fd, uint32_t uid, uint32_t gid) {
    return sftp_fs_chown(path_of(fd), uid, gid);
}

static int truncate_at(int fd, uint64_t size) {
    fs_file_t *f = open_files[fd];
    // A handle opened for reading only fails here: the layer refuses its write and its truncate.
    uint64_t now = size_of(fd);
    if (size > now)
        return fill_gap(f, now, size) ? 0 : -1;
    return seek(f, size) && fs_truncate(f) == FS_OK ? 0 : -1;
}

int sftp_fs_ftruncate(int fd, uint64_t size) {
    if (!get(fd) || !changeable(paths[fd]))
        return -1;
    int r = truncate_at(fd, size);
    size_of(fd);
    return r;
}

int sftp_fs_truncate(const char *path, uint64_t size) {
    int fd = sftp_fs_open(path, SFTP_FS_WRITE);         // an existing file only
    if (fd < 0)
        return -1;
    int r = sftp_fs_ftruncate(fd, size);
    return sftp_fs_close(fd) == 0 ? r : -1;
}

// A time the card can't hold (after 2038) is accepted and the date left as it is, as tar does:
// failing it would fail the whole request, after the size and mode were applied, and scp -p would
// say so. The layer's fs_set_times() refuses such a time (FS_INVAL), so it isn't asked. One the
// card holds is set, a date before 1980 too (FatFs refused those, as the 0 or 1 of
// reproducible-build trees; the user's decision 5 of 2026-12-14).
int sftp_fs_settime(const char *path, uint32_t mtime) {
    if (!changeable(path))
        return -1;
    if (!fs_time_ok(mtime))
        return 0;
    if (fs_set_times(sftp_fs_cred(), path, fs_time_s(mtime)) != FS_OK)
        return -1;
    changed("set the time of", path, NULL);
    return 0;
}

// The handle stays open, so this isn't fs_close_at(): a later write stamps the file again, as on
// Unix, and its close then stamps it too.
int sftp_fs_fsettime(int fd, uint32_t mtime) {
    fs_file_t *f = get(fd);
    if (!f || !changeable(path_of(fd)))
        return -1;
    if (!fs_time_ok(mtime))
        return 0;
    // Written data's own stamp first, or the close would put the current time over this one.
    if (fs_sync(f) != FS_OK)
        return -1;
    return sftp_fs_settime(paths[fd], mtime);
}
