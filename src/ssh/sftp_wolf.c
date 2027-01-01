// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfSSH's SFTP server (src/wolfsftp.c in wolfSSH) with SOS's file functions.
//
// wolfSSH is built with its user file system (WOLFSSH_USER_FILESYSTEM, config/user_settings.h):
// with NO_FILESYSTEM as well, wolfssh/port.h then defines no file macro at all, and this file
// defines every one wolfsftp.c uses, before it includes wolfsftp.c. Everything goes through the
// file layer (src/fs), as the credential of the session being served (sftp_fs.h, users.md §7):
// files and the changes by way of src/ssh/sftp_fs.c (positioned reads and writes, overwriting,
// the write check: what wolfSSH's FatFs port, used until #1196, got wrong), directories and
// attributes from here. Every call is tested by the layer against owners and modes.
//
// What a client sees is what the FatFs port showed (listing, attributes, sizes, times, status
// codes), with two changes the user decided on 2026-12-12 and 2026-12-14 (ext4.md §8, SFTP), as
// the layer has no FAT attributes and every entry has a date, 0 included (1970-01-01): see
// sftp_attrs() below.

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h>
#include <wolfssh/wolfsftp.h>

#include "fs/fs.h"
#include "fs/fs_backend.h"            // fs_access_ok()
#include "ssh/sftp_fs.h"
#include "time/timeconv.h"

#ifndef WOLFSSH_USER_FILESYSTEM
#error "wolfSSH's SFTP server is built with its user file system (config/user_settings.h)"
#endif

// --- what port.h's own ports define ------------------------------------------------------------

// The guess port.h makes without autoconf (its SFTP block, which NO_FILESYSTEM leaves out). Only
// the client's get and put read it.
#ifndef SIZEOF_OFF_T
#if defined(SIZEOF_LONG) && SIZEOF_LONG == 8
#define SIZEOF_OFF_T 8
#else
#define SIZEOF_OFF_T 4
#endif
#endif

// port.h's, from the same block: the two words of a split file offset as one value (SETSTAT's
// and FSETSTAT's sizes; reads and writes take the two words to sftp_fs.c).
static inline int wResolveOffset(const unsigned int *shortOffset, word64 maxOffset,
                                 word64 *offset) {
    word64 combined;
    if (shortOffset == NULL || offset == NULL)
        return -1;
    combined = ((word64)shortOffset[1] << 32) | (word64)shortOffset[0];
    if (combined > maxOffset)
        return -1;
    *offset = combined;
    return 0;
}

// --- why a call failed -------------------------------------------------------------------------

// What the last of the calls below returned whose failure wolfsftp.c answers through
// SFTP_FailStatus() (OPEN, OPENDIR, REMOVE, RENAME, STAT, LSTAT): each goes through told(). It asks
// right after the failed call, and SFTP runs on core 0, one request at a time.
static int last_call;
static int told(int ret) {
    last_call = ret;
    return ret;
}
// wolfsftp-permission-denied.patch: a refusal for want of a right is told to the client as such.
#define WOLFSSH_SFTP_FAIL_STATUS(fallback) \
    (last_call == WS_PERMISSIONS ? WOLFSSH_FTP_PERMISSION : (fallback))

// --- files: sftp_fs.c --------------------------------------------------------------------------

#define WFD int
#define WOLFSSH_O_RDONLY            SFTP_FS_READ
#define WOLFSSH_O_WRONLY            SFTP_FS_WRITE
#define WOLFSSH_O_RDWR              (SFTP_FS_READ | SFTP_FS_WRITE)
#define WOLFSSH_O_CREAT             SFTP_FS_CREAT
#define WOLFSSH_O_TRUNC             SFTP_FS_TRUNC
#define WOLFSSH_O_APPEND            SFTP_FS_APPEND
#define WOLFSSH_O_EXCL              SFTP_FS_EXCL    // the FatFs port's was 0: lost (#521, F118)
#define WOPEN(fs, f, m, p)          told(sftp_fs_open_mode((f), (m), (p)))  // p: the client's mode
#define WPREAD(fs, fd, b, s, o)     sftp_fs_pread((fd), (b), (s), (o))
#define WPWRITE(fs, fd, b, s, o)    sftp_fs_pwrite((fd), (b), (s), (o))
#define WCLOSE(fs, fd)              sftp_fs_close((fd))
// Changes go through the layer's test of owners and modes (in sftp_fs.c) and report failures as
// wolfsftp.c expects (the FatFs port returned FatFs codes, > 0 on failure, where it tests for < 0).
#define WREMOVE(fs, p)              told(sftp_fs_remove((p)))
#define WRENAME(fs, o, n)           told(sftp_fs_rename((o), (n)))
#define WMKDIR(fs, p, m)            sftp_fs_mkdir_mode((p), (m))
#define WRMDIR(fs, p)               sftp_fs_rmdir((p))
// The start directory when the server has set none. Never asked: pico-sshd's server.c sets "/"
// for every session (wolfSSH_SFTP_SetDefaultPath()), and the layer has no current directory.
#define WGETCWD(fs, r, rSz)         sftp_getcwd((r), (rSz))
static char *sftp_getcwd(char *r, size_t rSz) {
    if (rSz < 2)
        return NULL;
    memcpy(r, "/", 2);
    return r;
}

// SOS serves SFTP and runs no SFTP client: wolfSSH's client get and put (wolfSSH_SFTP_Get(),
// _Put()) are compiled and never called, so never linked. Their local file fails at the open.
#define WFILE                       int
#define WFOPEN(fs, f, fn, m)        ((void)(f), (void)(fn), (void)(m), -1)
#define WFCLOSE(fs, f)              ((void)(f), 0)
#define WFREAD(fs, b, s, a, f)      ((void)(b), (void)(s), (void)(a), (void)(f), 0)
#define WFWRITE(fs, b, s, a, f)     ((void)(b), (void)(s), (void)(a), (void)(f), 0)
#define WFSEEK(fs, s, o, w)         ((void)(s), (void)(o), (void)(w), -1)

// Attribute changes (SETSTAT, FSETSTAT, #676): sizes, modes, owners and modification times are
// set, each through the layer's own rights (permissions.md §3, §4). See src/ssh/sftp_fs.h.
#define WTRUNCATE(fs, f, sz)        sftp_fs_truncate((f), (sz))
#define WFTRUNCATE(fs, fd, sz)      sftp_fs_ftruncate((fd), (sz))
#define WSETTIME(fs, f, a, m)       sftp_fs_settime((f), (m))
#define WFSETTIME(fs, fd, a, m)     sftp_fs_fsettime((fd), (m))
#define WCHOWN(fs, f, u, g)         sftp_fs_chown((f), (u), (g))
#define WFCHOWN(fs, fd, u, g)       sftp_fs_fchown((fd), (u), (g))
// Permissions: these stand in for wolfsftp.c's SFTP_SetMode() and SFTP_SetModeHandle(), which
// call a chmod. wolfsftp.c gives the mode's bits of 0777 (WOLFSSH_SFTP_SAFE_MODE), and here the
// sticky bit too, as the shell's chmod takes it: the layer keeps it on directories alone.
#undef WOLFSSH_SFTP_SAFE_MODE
#define WOLFSSH_SFTP_SAFE_MODE(m) ((m) & 01777)
#define WOLFSSH_SFTP_SETMODE
#define WOLFSSH_SFTP_SETMODEHANDLE
static int SFTP_SetMode(void *fs, char *name, word32 mode) {
    (void)fs;
    return sftp_fs_chmod(name, mode) == 0 ? WS_SUCCESS : WS_BAD_FILE_E;
}
static int SFTP_SetModeHandle(void *fs, WFD handle, word32 mode) {
    (void)fs;
    return sftp_fs_fchmod(handle, mode) == 0 ? WS_SUCCESS : WS_BAD_FILE_E;
}

// --- directories: the file layer ---------------------------------------------------------------

// An open directory handle. wolfSSH opens a WDIR on its stack and then copies it into its list
// of handles, and a layer handle must not move while it is open (the layer knows it by its
// address): so a WDIR is a pointer to this, on the heap from OPENDIR to CLOSE. The entry
// fs_readdir() last gave is kept here too, off the stack.
typedef struct {
    fs_dir_t dir;
    fs_stat_t st;                       // the entry last read
    unsigned unasked;                   // entries still to read before dir_ask() again
    bool shown;                         // dir_ask()'s last answer
    char path[];                        // as OPENDIR gave it
} sftp_dir_t;

#define WDIR sftp_dir_t *

// Directory handles are counted per session and in all (sftp_fs.h). Every use in wolfsftp.c is
// inside a function with the session at hand as `ssh` (OPENDIR, CLOSE, the end of the session).
// OPENDIR closes nothing after a failed open: the block is freed here then.
static int sftp_opendir(sftp_dir_t **d, const char *path, const void *session) {
    size_t len = strlen(path);
    sftp_dir_t *nd = WMALLOC(sizeof(*nd) + len + 1, NULL, DYNTYPE_SFTP);
    *d = nd;
    if (!nd)
        return -1;
    memset(nd, 0, sizeof(*nd));
    memcpy(nd->path, path, len + 1);
    int err = sftp_fs_opendir(&nd->dir, path, session);
    if (err != 0) {
        WFREE(nd, NULL, DYNTYPE_SFTP);
        *d = NULL;
        return err;                     // WS_PERMISSIONS: a refusal (told())
    }
    return 0;
}

static int sftp_closedir(sftp_dir_t **d, const void *session) {
    sftp_dir_t *od = *d;
    if (!od)
        return -1;
    int r = sftp_fs_closedir(&od->dir, session);
    WFREE(od, NULL, DYNTYPE_SFTP);
    *d = NULL;
    return r;
}

#define WOPENDIR(fs, h, c, d)       told(sftp_opendir((c), (d), ssh))
#define WCLOSEDIR(fs, d)            sftp_closedir((d), ssh)
// Asked by OPENDIR before it opens (the patched wolfsftp.c): a directory over the limits is
// refused with FAILURE, as at wolfSSH's own cap, not as a directory that couldn't be opened.
#define WOLFSSH_SFTP_DIRS_FULL(ssh) sftp_fs_dirs_full(ssh)

// --- attributes: the file layer ----------------------------------------------------------------

// An entry's attributes: its size, permissions and modification time, which is the access time too.
//
// Changed on the user's decisions of 2026-12-12 and 2026-12-14 (ext4.md §8, SFTP), and for
// permissions.md §10:
//   - each entry's own mode, owner and group (uid and gid, as the inode has them), with its kind:
//     040000 for a directory, 0120000 a link, 0100000 anything else. Until then every file was
//     0100755 and every directory 040755.
//   - a time of 0 is a date, 1970-01-01, sent as it is. The port sent 312768000 (1979-11-30, what
//     its mktime() made of FAT's date 0, which exFAT gave a file being created or emptied).
static void sftp_attrs(const fs_stat_t *st, WS_SFTP_FILEATRB *atr) {
    WMEMSET(atr, 0, sizeof(WS_SFTP_FILEATRB));
    atr->flags = WOLFSSH_FILEATRB_SIZE | WOLFSSH_FILEATRB_PERM | WOLFSSH_FILEATRB_TIME |
                 WOLFSSH_FILEATRB_UIDGID;
    atr->sz[0] = (word32)st->size;
    atr->sz[1] = (word32)(st->size >> 32);
    word32 kind = st->kind == FS_KIND_DIR ? 040000 : st->kind == FS_KIND_LINK ? 0120000 : 0100000;
    atr->per = kind | (st->mode & 07777);
    atr->uid = st->uid;
    atr->gid = st->gid;
    atr->mtime = (word32)st->mtime.sec;
    atr->atime = atr->mtime;
}

// d->shown: whether the session may still search the directory and the way to it, and it is still
// the one at its path. fs_readdir() doesn't ask: the layer tests a directory's rights when it is
// opened. False when that can't be told (a failed read), which is no answer about the rights.
static bool dir_ask(sftp_dir_t *d, const fs_cred_t *who) {
    fs_id_t id;
    d->shown = false;
    fs_err_t err = fs_stat(who, d->path, &d->st);
    if (sftp_fs_refused(err) || err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR)
        return true;                    // refused, or moved away
    if (err != FS_OK || fs_dir_id(&d->dir, &id) != FS_OK)
        return false;
    d->shown = d->st.id.ino == id.ino && d->st.id.gen == id.gen &&
               fs_access_ok(who, d->st.uid, d->st.gid, d->st.mode, true, FS_ACC_X);
    return true;
}

// A listing's next entry, by wolfSSH's hook: its name and attributes as the one fs_readdir() gave
// them. wolfsftp.c's own readdir looks each name up again by its path, which costs the Pico 2 W's
// small block cache several card reads an entry. That lookup also tested the rights again, so
// that a right taken away hid the attributes in a listing already open: dir_ask() asks for it
// before the first entry and then once for as many as a reply holds. While it says no,
// the names are listed without attributes, as they were.
//
// The answers, as wolfsftp.c takes them: WS_MEMORY_E
// is FAILURE, whatever failed, and any other error is the end of the directory (EOF). So a failed
// read must say WS_MEMORY_E, or the listing would end short with nothing said.
#define WOLFSSH_SFTP_NAME_READDIR
static int SFTP_Name_readdir(void *fs, WDIR *dir, WS_SFTPNAME *out) {
    sftp_dir_t *d = *dir;
    (void)fs;
    // A directory opened while the session's login was good is read no further once it isn't:
    // the handle carries no credential of its own, so the session being served is asked again.
    const fs_cred_t *who = sftp_fs_cred();
    if (!d || !who)
        return WS_MEMORY_E;
    if (d->unasked == 0) {
        if (!dir_ask(d, who))
            return WS_MEMORY_E;
        d->unasked = WOLFSSH_MAX_SFTP_READDIR;
    }
    d->unasked--;
    if (fs_readdir(&d->dir, &d->st) != FS_OK) {
        d->unasked = 0;
        return WS_MEMORY_E;
    }
    size_t n = strlen(d->st.name);
    if (n == 0)
        return WS_EOF;
    out->fName = WMALLOC(n + 1, out->heap, DYNTYPE_SFTP);
    if (!out->fName)
        return WS_MEMORY_E;
    memcpy(out->fName, d->st.name, n + 1);
    out->fSz = (word32)n;
    if (d->shown)
        sftp_attrs(&d->st, &out->atrb);
    else
        WMEMSET(&out->atrb, 0, sizeof(out->atrb));
    return WS_SUCCESS;
}

// fs_stat() for the attributes. Its fs_stat_t (296 bytes) is SFTP's one static (sftp_fs_scratch()),
// not on the stack nor a heap block (which could fail where the FatFs port's stat couldn't): SFTP
// runs on core 0, one request at a time, and nothing here is reentered.
static int sftp_stat(const char *path, WS_SFTP_FILEATRB *atr) {
    fs_stat_t *st = sftp_fs_scratch();
    int err = sftp_fs_stat(path, st);           // the session being served (sftp_fs.h)
    if (err != 0)
        return err == WS_PERMISSIONS ? WS_PERMISSIONS : WS_BAD_FILE_E;
    sftp_attrs(st, atr);
    return WS_SUCCESS;
}

// STAT and LSTAT. As the FatFs port: "/" is a directory with no size or time, unread, so there
// without a card too. The port's drives ("0:/") went with FatFs: a ':' is a name's byte.
static int SFTP_GetAttributes(void *fs, const char *fileName, WS_SFTP_FILEATRB *atr,
                              byte noFollow, void *heap) {
    (void)fs;
    (void)noFollow;                     // the layer follows no link (ext4.md §4.7)
    (void)heap;
    WMEMSET(atr, 0, sizeof(WS_SFTP_FILEATRB));
    if (fileName[0] == WS_DELIM && !fileName[1]) {
        atr->flags |= WOLFSSH_FILEATRB_PERM;
        atr->per |= 040000;
        return told(WS_SUCCESS);
    }
    return told(sftp_stat(fileName, atr));
}

// FSTAT: of the open file, not by the name it was opened with, which may be another file's by now.
// atr is untouched on a failure (FSTAT's wolfSSH code says only "failure").
static int SFTP_GetAttributes_Handle(WOLFSSH *ssh, WFD fd, char *name, WS_SFTP_FILEATRB *atr) {
    fs_stat_t *st = sftp_fs_scratch();
    (void)ssh;
    (void)name;
    if (atr == NULL || sftp_fs_fstat(fd, st) != 0)
        return WS_FATAL_ERROR;
    sftp_attrs(st, atr);
    return WS_SUCCESS;
}

#ifndef PRINTF
#define PRINTF(...) ((void)0)
#endif

// wolfsftp.c's buffers (DYNTYPE_BUFFER: requests, replies, paths) go where the build says, its
// states and names (the other types) where they always did. WFREE() takes them all.
#ifdef WOLFSSH_SFTP_BUFFER_MALLOC
#undef WMALLOC
#define WMALLOC(s, h, t) \
    ((t) == DYNTYPE_BUFFER ? WOLFSSH_SFTP_BUFFER_MALLOC((s), (h)) : XMALLOC((s), (h), (t)))
#endif

// A request's path: up to 511 bytes (#1427), the longest the file layer takes. wolfSSH's limit
// (WOLFSSH_MAX_FILENAME, 256 in wolfssh/ssh.h) sizes two things: the path arrays of wolfsftp.c's
// request handlers, on the stack while a request is served, and in wolfssh/internal.h the two
// names of an SFTP_OFST, three of which are in every session's WOLFSSH (its client's resumed
// transfers; SOS's server never uses them). Raised in config/user_settings.h it would grow both,
// and every SSH session, shells too, by 1,536 bytes. Raised here, after wolfSSH's headers and
// before wolfsftp.c, it grows the handlers' arrays alone and a session keeps its size. The one
// place in wolfsftp.c that fills an SFTP_OFST checks against the field's own size
// (src/ssh/patches/wolfsftp-long-paths.patch).
_Static_assert(sizeof(((SFTP_OFST *)0)->from) == 256 && sizeof(((SFTP_OFST *)0)->to) == 256,
               "SFTP_OFST's names are wolfSSH's size: a session doesn't grow");
_Static_assert(WOLFSSH_MAX_FILENAME == 256,
               "wolfSSH's own limit, not one from config/user_settings.h: see the comment above");
#undef WOLFSSH_MAX_FILENAME
#define WOLFSSH_MAX_FILENAME 512

// wolfSSH's src/wolfsftp.c with SOS's patches, made in the build directory (SOS_WOLFSFTP_C, set
// by cmake/wolfssh_patch.cmake).
#include SOS_WOLFSFTP_C
