// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pkg pack` and `pkg build` (pkgpack.h): one job.
//
//   KEY        with -s: the signing key, opened with the passphrase that was asked for (pkgsign.h)
//   MAKE       `pkg build` of a program in C: `make` in the directory, as an inner line (shell.h, shell_sub_start())
//   LOOK       every file below PKG.in's directory, and which of them it takes (pkgrecipe.h)
//   HASH       each file read once, for its SHA-256
//   BEGIN      PKG written in memory, and checked as an install will check it, and signed; then <archive>.part is made
//   WRITE      PKG, PKG.sig and the files into it, each held to its hash: one that changed since is refused
//
// PKG comes first in an archive and has every hash, so the files are read twice. What PKG says is the same,
// byte for byte, as pack.py's for the same files (tests/pkg-packed.sh: the apps in Lua).

#include "pkg/pkgpack.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/gzw.h"
#include "files/partname.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/tar_write.h"
#include "files/walk.h"
#include "pkg/pkgarea.h"
#include "pkg/pkgfile.h"
#include "pkg/pkgrecipe.h"
#include "pkg/pkgsign.h"

#define STEP_US   20000             // work per job step before letting the main loop run
#define DIR_MAX   256               // the app's directory, and the archive's path
#define FROM_MAX  (DIR_MAX + PKG_PATH_MAX + 1)
#define FILES_MAX 512               // a PKG of 32 KB can't list more
#define FILE_LINE (sizeof("file:  \n") - 1 + 64)    // a file's line in PKG, without its path
#define BUF       4096
#define DATE      1766620800        // every entry's, as pack.py's: the same files give the same archive
#define KEEP      ((unsigned)heap_reserve())        // heap left free, as tar's
_Static_assert(PKG_TEXT_MAX / (FILE_LINE + sizeof("bin/a") - 1) < FILES_MAX, "file[] holds them");
_Static_assert(BUF >= TARW_HEADER_MAX, "a header fits the buffer");

typedef enum { KEY, MAKE, LOOK, HASH, BEGIN, WRITE } state_t;

typedef struct {
    uint64_t size;
    uint8_t sha256[WC_SHA256_DIGEST_SIZE];
    bool of_cc;                     // in cc's directory, not the app's
    bool program;                   // 0755 in the archive: a launcher, or a script
    uint8_t skip;                   // its name in that directory is `path` from here on
    char path[];                    // in the package
} item_t;

typedef struct job {
    struct job *live_next;          // the builds running now (pkgpack_cwd_nth())
    const shell_t *owner;
    state_t state;
    bool build, force, line_runs, made, walking, in_open, hashing, packing;
    files_card_t card;              // the card it began on
    files_hold_t hold;              // from LOOK on: make holds what it needs itself
    const void *big;                // bigjob_end()'s; NULL while make runs, as its lines may want the turn
    shell_sub_t *sub;               // MAKE: its line (HEAP_SHELL, as make's own and sh's), and the directory it runs in
    char line_cwd[SHELL_PATH_MAX];
    const fs_cred_t *who;
    pkgsign_t *key;                 // NULL: not signed
    char *recipe_text;
    pkgrecipe_t recipe;
    char dir[DIR_MAX];              // the app's directory
    char cc[PKGAREA_PATH];          // the installed cc's
    char arc[DIR_MAX], part[DIR_MAX + sizeof(PARTNAME_SUFFIX)];
    item_t *file[FILES_MAX];        // by path, as PKG has them
    unsigned files, at;
    size_t text_len;                // PKG's length, with the files taken so far
    char *text;
    walk_t walk;
    fs_time_t newest;               // of the sources in C below PKG.in, and which it is ("": none)
    char newest_name[PKG_PATH_MAX + 1];
    fs_file_t in, out;
    fs_id_t part_id;                // the .part made: only this one is installed or deleted
    uint64_t left, got;             // of the file being read
    uint64_t written, synced_at, made_bytes;
    wc_Sha256 sha;
    gzw_t gzw;
    size_t zlen;
    char from[FROM_MAX];
    fs_stat_t st;                   // 296 bytes, not on the stack
    uint8_t buf[BUF], zbuf[BUF];
} job_t;

static job_t *live;

const char *pkgpack_cwd_nth(unsigned i, const shell_t **sh) {
    for (job_t *j = live; j; j = j->live_next)
        if (!i--) {
            *sh = j->owner;
            return j->line_cwd;     // while make steps, the shell's own (swapped): in use too
        }
    return NULL;
}

#define SAY(...) files_say(sh, 1, "pkg: ", __VA_ARGS__, NULL)

// --- the end -------------------------------------------------------------------------------------

static void close_in(job_t *j) {
    if (j->in_open)
        (void)fs_close(&j->in);
    j->in_open = false;
    if (j->hashing)
        wc_Sha256Free(&j->sha);
    j->hashing = false;
}

static bool job_end(shell_t *sh, job_t *j) {
    for (job_t **p = &live; *p; p = &(*p)->live_next)
        if (*p == j) {
            *p = j->live_next;
            break;
        }
    close_in(j);
    if (j->walking)
        walk_stop(&j->walk);
    if (j->made) {                              // never on another card: the name there is somebody's
        (void)fs_close(&j->out);
        if (!files_card_changed(j->card))
            (void)files_remove_made(sh, "pkg", j->who, j->part, &j->part_id);
    }
    if (j->packing)
        gzw_end(&j->gzw);
    for (unsigned i = 0; i < j->files; i++)
        heap_release(HEAP_FILES, j->file[i]);
    heap_release(HEAP_SHELL, j->sub);
    pkgsign_free(j->key);
    heap_release(HEAP_FILES, j->text);
    heap_release(HEAP_FILES, j->recipe_text);
    if (j->hold)
        files_release(j->hold);
    if (j->big)
        bigjob_end(j->big);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool give_up(shell_t *sh, job_t *j, const char *what, const char *why) {
    SAY(what, ": ", why);
    SAY("nothing packed");
    shell_job_failed(sh);
    return job_end(sh, j);
}

// --- building ------------------------------------------------------------------------------------

static void cwd_swap(shell_t *sh, job_t *j) {
    char tmp[SHELL_PATH_MAX];
    memcpy(tmp, sh->cwd, sizeof(tmp));
    memcpy(sh->cwd, j->line_cwd, sizeof(tmp));
    memcpy(j->line_cwd, tmp, sizeof(tmp));
}

// The turn and the memory for packing, asked for only now, and the first look at the directory.
static bool begin_look(shell_t *sh, job_t *j) {
    size_t need = heap_bulk_sram(PKG_TEXT_MAX) + gzw_heap();
    if (!heap_admits(need + KEEP)) {
        shell_eprintf(sh, "pkg: not enough memory: needs %u KB more and keeps %u KB free; %u KB free\n",
                      (unsigned)(need / 1024), KEEP / 1024, (unsigned)(heap_free() / 1024));
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    const char *other = bigjob_try_begin("pkg", shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "pkg: ", other);
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    j->big = shell_job_owner(sh);
    j->hold = files_hold();
    if (files_card_changed(j->card))
        return give_up(sh, j, j->dir, FILES_CARD_CHANGED);
    j->walking = walk_start(&j->walk, j->who, j->dir);
    j->state = LOOK;
    return j->walking || give_up(sh, j, j->dir, "path too long");
}

static bool make(shell_t *sh, job_t *j) {
    char line[sizeof("make") + PKGRECIPE_PROGRAMS * (PKG_NAME_MAX + 1)] = "make";     // by name: the Makefile's first target may be another
    for (unsigned i = 0; i < j->recipe.programs; i++)
        strcat(strcat(line, " "), j->recipe.program[i]);
    const char *bad = NULL;
    shell_sub_result_t r;
    if (!j->line_runs) {
        SAY(line, ", in ", j->dir);
    }
    cwd_swap(sh, j);
    if (j->line_runs)
        r = shell_sub_step(sh, j->sub, false);
    else if ((bad = shell_sub_check(sh, line, false, (char *)j->buf, BUF)))
        r = SHELL_SUB_FAILED;
    else
        r = shell_sub_start(sh, j->sub, line);
    cwd_swap(sh, j);
    j->line_runs = r == SHELL_SUB_RUNS;
    if (j->line_runs)
        return true;
    if (bad)
        SAY(bad);
    if (r != SHELL_SUB_DONE)
        return give_up(sh, j, line, "failed");
    shell_job_ready(sh);
    return begin_look(sh, j);
}

// --- which files ---------------------------------------------------------------------------------

// `rel` of the app's directory (or cc's) as `before` + `rel` in the package, sorted in. One that is there already
// gives way, as in pack.py. NULL, or why not.
static const char *add(job_t *j, const char *before, const char *rel, bool of_cc) {
    size_t b = strlen(before), n = b + strlen(rel);
    if (n > PKG_PATH_MAX)
        return "path too long";
    for (const char *c = rel; *c; c++)          // a '\n' in a name would be a line of PKG
        if ((unsigned char)*c < ' ' || *c == 0x7f)
            return "control character in its name";
    item_t *f = heap_zalloc_in(HEAP_FILES, HEAP_BULK, sizeof(*f) + n + 1);
    if (!f)
        return "out of memory";
    memcpy(f->path, before, b);
    strcpy(f->path + b, rel);
    f->skip = (uint8_t)b;
    f->of_cc = of_cc;
    unsigned i = j->files;
    while (i && strcmp(j->file[i - 1]->path, f->path) > 0)
        i--;
    if (i && !strcmp(j->file[i - 1]->path, f->path)) {
        heap_release(HEAP_FILES, j->file[i - 1]);
        j->file[i - 1] = f;
        return NULL;
    }
    if (j->files == FILES_MAX || j->text_len + FILE_LINE + n > PKG_TEXT_MAX) {
        heap_release(HEAP_FILES, f);
        return "too many files: its PKG would be over 32 KB";
    }
    memmove((void *)&j->file[i + 1], (const void *)&j->file[i], (j->files - i) * sizeof(j->file[0]));
    j->file[i] = f;
    j->files++;
    j->text_len += FILE_LINE + n;
    return NULL;
}

static const char *add_app(job_t *j, const char *rel, bool of_cc) {
    char before[PKG_NAME_MAX + 8];
    snprintf(before, sizeof(before), "apps/%s/", j->recipe.pkg.name);
    return add(j, before, rel, of_cc);
}

// The licences that go with a program in C: the files right in the directory of the package cc, as its PKG lists
// them (sdk/tools/build-self.sh); the rest of it is in directories. NULL, or why not.
static const char *add_licences(shell_t *sh, job_t *j) {
    static const char in[] = "apps/cc/", none[] = "they are in the package cc, which isn't installed";
    pkgarea_t area;
    pkg_t *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*p));
    const char *why = NULL;
    bool may_pass;
    size_t len;
    char *text = NULL;
    if (!p)
        return "out of memory";
    if (!shell_is_root(sh)) {                   // this user's own first
        files_home_dir(j->who->uid, shell_user(sh), j->cc, sizeof(j->cc));
        if (strcmp(j->cc, "/") != 0 && pkgarea_home(&area, j->who, j->cc))
            text = pkgarea_pkg(&area, "cc", &len, p, &why, &may_pass);
    }
    if (!text && !why) {
        pkgarea_system(&area, j->who);
        text = pkgarea_pkg(&area, "cc", &len, p, &why, &may_pass);
    }
    heap_release(HEAP_FILES, p);
    if (!text)
        return why ? why : none;
    pkgarea_path(&area, j->cc, "apps/", "cc");
    pkg_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*f));
    why = f ? none : "out of memory";
    for (size_t at = 0; f && (!why || why == none) && pkg_next_file(text, len, &at, f);)
        if (!strncmp(f->path, in, sizeof(in) - 1) && !strchr(f->path + sizeof(in) - 1, '/'))
            why = add_app(j, f->path + sizeof(in) - 1, true);
    heap_release(HEAP_FILES, f);
    heap_release(HEAP_FILES, text);
    return why;
}

static bool looked(shell_t *sh, job_t *j) {
    walk_stop(&j->walk);
    j->walking = false;
    if (pkgrecipe_unmet(&j->recipe, j->from))
        return give_up(sh, j, j->from, "PKG.in names it, and there is no such file");
    for (unsigned i = 0; i < j->recipe.programs; i++) {
        snprintf(j->from, sizeof(j->from), "%s/%s", j->dir, j->recipe.program[i]);
        fs_err_t err = fs_stat(j->who, j->from, &j->st);
        if (err == FS_NOENT)
            return give_up(sh, j, j->from, "not built yet ('make' in that directory)");
        const char *why = err != FS_OK ? fs_strerror(err) : j->st.kind != FS_KIND_FILE ? "not a file"
                                                          : add(j, "bin/", j->recipe.program[i], false);
        if (why)
            return give_up(sh, j, j->from, why);
        if (!j->sub && j->newest_name[0] && fs_time_after(j->newest, j->st.mtime)) {     // sub: make has judged
            SAY(j->from, ": older than ", j->newest_name, ": build it again");
            return give_up(sh, j, "the program", "not up to date");
        }
    }
    j->at = 0;
    j->state = HASH;
    if (!j->recipe.licences)
        return true;
    const char *why = add_licences(sh, j);
    return why ? give_up(sh, j, "the licences that go with a program in C", why) : true;
}

// One entry of the tree.
static bool look(shell_t *sh, job_t *j) {
    int err;
    walk_event_t e = walk_next(&j->walk, &j->st, &err);
    const char *path = walk_path(&j->walk);
    if (e == WALK_ERROR)
        return give_up(sh, j, path, walk_strerror(err));
    if (e == WALK_END)
        return looked(sh, j);
    if (e != WALK_FILE || j->st.kind != FS_KIND_FILE || !strcmp(path, j->arc) || !strcmp(path, j->part))
        return true;
    const char *rel = path + (strcmp(j->dir, "/") != 0 ? strlen(j->dir) : 0) + 1;
    const char *why = NULL, *dot = strrchr(rel, '.');
    if (dot && (!strcmp(dot, ".c") || !strcmp(dot, ".h") || !strcmp(dot, ".S")) && strlen(rel) <= PKG_PATH_MAX &&
        (!j->newest_name[0] || fs_time_after(j->st.mtime, j->newest))) {
        j->newest = j->st.mtime;
        strcpy(j->newest_name, rel);
    }
    switch (pkgrecipe_takes(&j->recipe, rel)) {
    case RECIPE_LEFT:
        break;
    case RECIPE_APP:
        why = add_app(j, rel, false);
        break;
    case RECIPE_PLACE:
        why = add(j, "", rel, false);
        break;
    }
    return why ? give_up(sh, j, rel, why) : true;
}

// --- reading them --------------------------------------------------------------------------------

static const char *open_item(job_t *j, const item_t *f) {
    const char *dir = f->of_cc ? j->cc : j->dir;
    snprintf(j->from, sizeof(j->from), "%s/%s", strcmp(dir, "/") != 0 ? dir : "", f->path + f->skip);
    fs_err_t err = fs_open(&j->in, j->who, j->from, FS_O_READ);
    if (err != FS_OK)
        return err == FS_BUSY ? "being written" : fs_strerror(err);
    j->in_open = true;
    j->got = 0;
    if (wc_InitSha256(&j->sha) != 0)
        return "out of memory";
    j->hashing = true;
    return NULL;
}

// The next piece into buf, hashed: *n is 0 at the file's end.
static const char *read_item(job_t *j, size_t *n) {
    fs_err_t err = fs_read(&j->in, j->buf, BUF, n);
    if (err != FS_OK)
        return fs_strerror(err);
    j->got += *n;
    return *n && wc_Sha256Update(&j->sha, j->buf, (word32)*n) != 0 ? "the hash failed" : NULL;
}

static const char *end_item(job_t *j, uint8_t sha256[WC_SHA256_DIGEST_SIZE]) {
    int bad = wc_Sha256Final(&j->sha, sha256);
    close_in(j);
    return bad ? "the hash failed" : NULL;
}

// OpenSSH's, or a PEM file's, as those that sign firmware: "-----BEGIN [<kind> ]PRIVATE KEY-----".
static bool is_private_key(const uint8_t *text, size_t n) {
    static const char begin[] = "-----BEGIN ", end[] = "PRIVATE KEY-----";
    const size_t b = sizeof(begin) - 1, e = sizeof(end) - 1;
    if (n < b + e || memcmp(text, begin, b) != 0)
        return false;
    for (size_t i = b; i + e <= n && i < 64 && text[i] != '\n'; i++)
        if (!memcmp(text + i, end, e))
            return true;
    return false;
}

static bool hash(shell_t *sh, job_t *j) {
    if (j->at == j->files) {
        j->state = BEGIN;
        return true;
    }
    item_t *f = j->file[j->at];
    size_t n;
    const char *why = j->in_open ? NULL : open_item(j, f);
    if (!why)
        why = read_item(j, &n);
    if (!why && j->got == n && is_private_key(j->buf, n))
        why = "a private key: whoever gets the package would have it";
    if (!why && n && j->got == n)               // the first piece
        f->program = !strncmp(f->path, "bin/", 4) || (n > 1 && !memcmp(j->buf, "#!", 2));
    if (!why && !n) {
        f->size = j->got;
        why = end_item(j, f->sha256);
        j->at++;
    }
    return why ? give_up(sh, j, j->from, why) : true;
}

// --- writing the archive -------------------------------------------------------------------------

static const char *put(job_t *j, size_t n) {
    size_t did;
    fs_err_t err = fs_write(&j->out, j->zbuf, n, &did);
    if (err == FS_OK)
        err = files_sync_if_due(&j->out, &j->synced_at);
    j->made_bytes += n;
    return err == FS_OK ? NULL : fs_strerror(err);
}

// Archive bytes through deflate, to the card when zbuf is full; `last`: there are no more.
static const char *emit(job_t *j, const void *data, size_t n, bool last) {
    const uint8_t *p = data;
    j->written += n;
    for (;;) {
        size_t room = BUF - j->zlen, made;
        if (!gzw_feed(&j->gzw, &p, &n, last, j->zbuf + j->zlen, room, &made))
            return j->gzw.error;
        j->zlen += made;
        bool end = !n && made < room && (!last || gzw_done(&j->gzw));
        if (j->zlen == BUF || (end && last && j->zlen)) {
            const char *why = put(j, j->zlen);
            j->zlen = 0;
            if (why)
                return why;
        }
        if (end)
            return NULL;
    }
}

static const char *emit_zeros(job_t *j, uint64_t n, bool last) {
    static const uint8_t zeros[TAR_BLOCK];
    const char *why = NULL;
    for (; !why && n > TAR_BLOCK; n -= TAR_BLOCK)
        why = emit(j, zeros, TAR_BLOCK, false);
    return why || (!n && !last) ? why : emit(j, zeros, (size_t)n, last);
}

static const char *emit_header(job_t *j, const char *path, uint64_t size, bool program) {
    size_t n = tarw_header_owned(j->buf, path, false, size, DATE, program ? 0755 : 0644, 0, 0);
    return n ? emit(j, j->buf, n, false) : "path too long";
}

static size_t put_line(char *to, const item_t *f) {
    static const char hex[] = "0123456789abcdef";
    char *p = to;
    memcpy(p, "file: ", 6);
    p += 6;
    for (unsigned i = 0; i < sizeof(f->sha256); i++) {
        *p++ = hex[f->sha256[i] >> 4];
        *p++ = hex[f->sha256[i] & 15];
    }
    *p++ = ' ';
    size_t n = strlen(f->path);
    memcpy(p, f->path, n);
    p[n] = '\n';
    return (size_t)(p - to) + n + 1;
}

static const char *emit_text(job_t *j, const char *name, const char *text, size_t n) {
    char path[PKG_NAME_MAX + 16];
    snprintf(path, sizeof(path), "apps/%s/%s", j->recipe.pkg.name, name);
    const char *why = emit_header(j, path, n, false);
    if (!why)
        why = emit(j, text, n, false);
    return why ? why : emit_zeros(j, tarw_pad(n), false);
}

// PKG, read back by what reads it at an install: what that wouldn't take isn't made.
static bool begin(shell_t *sh, job_t *j) {
    j->text = heap_alloc_in(HEAP_FILES, HEAP_BULK, j->text_len);
    if (!j->text)
        return give_up(sh, j, "PKG", "out of memory");
    size_t n = pkgrecipe_head(&j->recipe, j->text);
    unsigned head = 0, line;
    for (size_t i = 0; i < n; i++)
        head += j->text[i] == '\n';
    for (unsigned i = 0; i < j->files; i++)
        n += put_line(j->text + n, j->file[i]);
    j->text_len = n;
    const char *why = pkg_read(j->text, n, &j->recipe.pkg, &line);
    if (!why && j->recipe.pkg.files != j->files)
        why = "PKG doesn't list what was taken";
    if (why)
        return give_up(sh, j, line > head && line - head <= j->files ? j->file[line - head - 1]->path : "PKG.in", why);
    size_t sig_len = 0;
    const char *sig = j->key ? pkgsign_sign(j->key, j->text, n, &sig_len) : NULL;
    if (j->key && !sig)
        return give_up(sh, j, pkgsign_by(j->key), "the signature couldn't be made");
    if (!gzw_init(&j->gzw, GZW_LEVEL))
        return give_up(sh, j, "packing", "out of memory");
    j->packing = true;
    fs_err_t err = files_open_new(&j->out, j->who, j->part, &j->part_id);
    if (err != FS_OK)
        return give_up(sh, j, j->part, err == FS_EXIST ? "exists (move or remove it)" : fs_strerror(err));
    j->made = true;
    j->synced_at = time_us_64();
    why = emit_text(j, "PKG", j->text, n);
    if (!why && sig)
        why = emit_text(j, "PKG.sig", sig, sig_len);
    if (why)
        return give_up(sh, j, j->arc, why);
    j->at = 0;
    j->state = WRITE;
    return true;
}

static bool finish(shell_t *sh, job_t *j) {
    const char *why = emit_zeros(j, tarw_end(j->written), true);
    if (why)
        return give_up(sh, j, j->arc, why);
    j->made = false;
    fs_err_t err = fs_close(&j->out);
    if (err != FS_OK) {
        (void)files_remove_made(sh, "pkg", j->who, j->part, &j->part_id);
        return give_up(sh, j, j->arc, fs_strerror(err));
    }
    files_install_t done = files_install_part(sh, "pkg", "package", j->part, &j->part_id, j->arc, j->force,
                                              FS_MODE_FILE, &why);
    if (done != FILES_INSTALLED) {
        if (done == FILES_NOT_INSTALLED) {
            (void)files_remove_made(sh, "pkg", j->who, j->part, &j->part_id);
            return give_up(sh, j, j->arc, why);
        }
        SAY(j->arc, ": ", why);                 // where the new one is has been said
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    char what[64];
    snprintf(what, sizeof(what), ": %u KB, %u file%s, ", (unsigned)((j->made_bytes + 1023) / 1024), j->files,
             j->files == 1 ? "" : "s");
    SAY("made ", j->arc, what, j->key ? "signed by " : "not signed", j->key ? pkgsign_by(j->key) : "");
    return job_end(sh, j);
}

static bool write_files(shell_t *sh, job_t *j) {
    if (j->at == j->files)
        return finish(sh, j);
    const item_t *f = j->file[j->at];
    static const char changed[] = "changed while it was packed";
    const char *why = NULL, *at = j->from;      // at: what `why` is about
    if (!j->in_open) {
        files_say(sh, 0, "  ", f->path, NULL);
        why = open_item(j, f);
        if (why)
            return give_up(sh, j, j->from, why);
        why = emit_header(j, f->path, f->size, f->program);
        return why ? give_up(sh, j, j->arc, why) : true;
    }
    size_t n;
    why = read_item(j, &n);
    if (!why && j->got > f->size)
        why = changed;                          // more than its header says
    if (!why && n) {
        at = j->arc;
        why = emit(j, j->buf, n, false);
    }
    if (!why && !n) {
        uint8_t sha256[WC_SHA256_DIGEST_SIZE];
        bool whole = j->got == f->size;
        why = end_item(j, sha256);
        if (!why && (!whole || memcmp(sha256, f->sha256, sizeof(sha256)) != 0))
            why = changed;
        if (!why) {
            at = j->arc;
            why = emit_zeros(j, tarw_pad(f->size), false);
        }
        j->at++;
    }
    return why ? give_up(sh, j, at, why) : true;
}

// What comes after the key: make, or the first look. False: it has ended.
static bool begin_work(shell_t *sh, job_t *j) {
    if (!j->build || !j->recipe.programs)
        return begin_look(sh, j);
    if (strlen(j->dir) >= sizeof(j->line_cwd))
        return give_up(sh, j, j->dir, "path too long to work in");
    j->sub = heap_zalloc(HEAP_SHELL, sizeof(*j->sub));
    if (!j->sub)
        return give_up(sh, j, "make", "out of memory");
    j->state = MAKE;
    strcpy(j->line_cwd, j->dir);
    j->live_next = live;
    live = j;
    j->sub->depth = shell_sub_depth(sh) + 1;            // make itself refuses to be too deep
    return true;
}

static bool open_key(shell_t *sh, job_t *j) {
    const char *why;
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++)
        if (!pkgsign_step(j->key, &why)) {
            if (why)
                return give_up(sh, j, j->from, why);
            shell_job_ready(sh);
            return begin_work(sh, j);
        }
    shell_job_ready(sh);
    return true;
}

// --- the job -------------------------------------------------------------------------------------

static bool pack_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (cancel || files_card_changed(j->card)) {
        if (j->line_runs) {
            const char *was = sh->stop_why;     // what make says it was stopped by
            if (!cancel)
                sh->stop_why = FILES_CARD_CHANGED;
            cwd_swap(sh, j);
            (void)shell_sub_step(sh, j->sub, true);
            cwd_swap(sh, j);
            sh->stop_why = was;
        }
        SAY("stopped: ", cancel ? shell_stop_reason(sh) : FILES_CARD_CHANGED, "; nothing packed");
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    if (j->state == KEY)
        return open_key(sh, j);
    if (j->state == MAKE)
        return make(sh, j);                     // when it goes on is for its line to say
    static bool (*const steps[])(shell_t *, job_t *) = {
        [LOOK] = look, [HASH] = hash, [BEGIN] = begin, [WRITE] = write_files};
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (!shell_job_room(sh, SHELL_ROOM_MAX))
            return true;
        if (!steps[j->state](sh, j))
            return false;
    }
    shell_job_ready(sh);
    return true;
}

// --- the command ---------------------------------------------------------------------------------

// PKG.in read, and the archive's name from it. NULL, or why not, with *what it is about.
static const char *prepare(shell_t *sh, job_t *j, const char *dir, const char **what) {
    fs_err_t err;
    size_t len;
    unsigned line;
    *what = dir;
    if (!path_resolve(sh->cwd, dir, j->dir, sizeof(j->dir)))
        return "path too long";
    snprintf(j->from, sizeof(j->from), "%s/PKG.in", strcmp(j->dir, "/") != 0 ? j->dir : "");
    *what = j->from;
    j->recipe_text = pkgarea_read(j->who, j->from, PKGRECIPE_MAX, &len, &err);
    if (!j->recipe_text)
        return err == FS_INVAL ? "too long" : fs_strerror(err);
    const char *why = pkgrecipe_read(j->recipe_text, len, &j->recipe, &line);
    if (why && line) {
        snprintf((char *)j->buf, BUF, "line %u: %s", line, why);
        return (char *)j->buf;
    }
    if (why)
        return why;
    char name[PKG_NAME_MAX + PKG_VERSION_TEXT + 8];
    snprintf(name, sizeof(name), "%s-%s.tgz", j->recipe.pkg.name, j->recipe.version);
    if (!path_resolve(sh->cwd, name, j->arc, sizeof(j->arc)) || !part_name(j->part, sizeof(j->part), j->arc))
        return "the archive's path is too long";
    *what = j->arc;
    err = fs_stat(j->who, j->arc, &j->st);
    if (err == FS_OK)
        return j->st.kind == FS_KIND_DIR ? "is a directory" : j->force ? NULL : "already exists (-f replaces it)";
    return err == FS_NOENT ? NULL : fs_strerror(err);
}

static void on_passphrase(shell_t *sh, char *answer, void *arg) {
    job_t *j = arg;
    const char *why = answer ? pkgsign_passphrase(j->key, answer) : "stopped";
    if (why)
        give_up(sh, j, j->from, why);
    else {
        SAY("opening the key: about ten seconds");
        shell_run_job(sh, pack_step, j);        // state KEY; the card is looked at first
    }
}

bool pkgpack_command(shell_t *sh, int argc, char **argv) {
    const char *dir = NULL, *key = NULL;
    bool force = false, build = !strcmp(argv[0], "build");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f"))
            force = true;
        else if (!strcmp(argv[i], "-s") && !key && i + 1 < argc && argv[i + 1][0])
            key = argv[++i];
        else if (dir || !argv[i][0] || argv[i][0] == '-')
            return false;
        else
            dir = argv[i];
    }
    if (build && shell_is_root(sh)) {           // its lines would have root's rights
        SAY("root doesn't build: a Makefile runs commands. Build as another user");
        shell_job_failed(sh);
        return true;
    }
    if (!sdcard_mount(sh))
        return true;
    if (!heap_admits(heap_bulk_sram(sizeof(job_t)) + KEEP)) {
        SAY("not enough memory");
        shell_job_failed(sh);
        return true;
    }
    // Holds file handles and their buffers: FS_HEAP_FILES (fs/fs.h)
    job_t *j = heap_zalloc_in(HEAP_FILES, FS_HEAP_FILES, sizeof(*j));
    if (!j) {
        SAY("out of memory");
        shell_job_failed(sh);
        return true;
    }
    j->card = files_card();
    j->owner = sh;
    j->who = files_cred(sh);
    j->force = force;
    j->build = build;
    const char *what, *why = prepare(sh, j, dir ? dir : ".", &what);
    if (why) {
        give_up(sh, j, what, why);
        return true;
    }
    if (j->recipe.value[RECIPE_SOURCE])
        SAY("its source package isn't made here: apps/pack.py makes it, on a computer");
    files_note_change(sh, j->arc);
    j->text_len = pkgrecipe_head(&j->recipe, (char *)j->buf);
    if (key) {
        why = NULL;
        if (!path_resolve(sh->cwd, key, j->from, sizeof(j->from)))
            why = "path too long";
        else
            j->key = pkgsign_open(j->who, j->from, &why);
        if (why)
            give_up(sh, j, key, why);
        else
            shell_ask(sh, "The signing key's passphrase: ", true, on_passphrase, j);
        return true;
    }
    if (begin_work(sh, j))
        shell_run_job(sh, pack_step, j);
    return true;
}
