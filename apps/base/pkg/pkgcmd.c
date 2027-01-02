// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `pkg` command (docs/design/packages.md §5, §6): one job, whose states follow the order the design gives.
//
//   RECOVER    what an earlier run left begun is finished or undone (pkgarea.h)
//   SCAN       the PKG of every package installed in the area
//   CHOOSE     what is named, found: an archive, or the index's newest (INDEX fetches it)
//   CHECK      each archive's PKG and signature read (GET downloads it first)
//   NEEDS      what they need and nobody has, found the same way; then CHECK again
//   JUDGE      every reason against it, all said; nothing is installed if there is one
//   UNPACK     a package into .new, each file against its hash; then PLACE, and the next one
//
// What counts is the PKG text that was checked. It stays in memory, and what is unpacked is compared with it:
// an archive changed in between, or an index that lied, installs nothing.

#include "pkg/pkgcmd.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "pico/stdlib.h"

#include "core/cardpaths.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/tar_parse.h"
#include "files/tarread.h"
#include "native/load.h"
#include "net/http.h"
#include "pkg/pkgarea.h"
#include "pkg/pkgfile.h"
#include "pkg/pkgkeys.h"
#include "pkg/pkgpack.h"
#include "pkg/pkgsign.h"
#include "pkg/pkgplan.h"
#include "pkg/sosnames.h"
#include "shell/byname.h"

#define PKG_REPOSITORY "https://raw.githubusercontent.com/j3m7/sos/packages/"

#define STEP_US     20000           // work per job step before letting the main loop run
#define WAIT_US 500000              // for a wake at most: the network's own timeout doesn't wake the job
#define ARGS_MAX    16              // names or archives in a line
#define RUN_MAX     32              // packages in a run, those they need too
#define INDEX_MAX   (64 * 1024)
#define URL_MAX     200             // the repository's; an archive's name goes behind it
#define LINE_ROOM   SHELL_ROOM_MAX  // for a package's lines
#define LIBS_MAX    8               // the system's libraries that packages in a home need
#define BUSY_US     (5 * 1000000)   // for a file that is being read: a start takes well under a second
#define FILES_MAX   512             // files in a package: a PKG of 32 KB can't list more
_Static_assert(PKG_TEXT_MAX / (sizeof("file: ") - 1 + 64 + sizeof(" bin/a\n") - 1) < FILES_MAX, "seen[] holds them");

typedef enum { DO_INSTALL, DO_UPDATE, DO_REMOVE, DO_LIST, DO_INFO, DO_AVAILABLE } what_t;

typedef enum {
    RECOVER, SCAN, CHOOSE, INDEX, CHECK, GET, READ_ARCHIVE, NEEDS, BESIDE, JUDGE, UNPACK, FREE, PLACE,
    PROGRAMS, TAKE_OUT, OFFERS, CLEAN,
} state_t;

// A package installed in the area.
typedef struct {
    pkg_t pkg;
} there_t;

// One to be installed: from an archive on the card, or an offer of the index, downloaded first.
typedef struct {
    pkg_t pkg;                      // an offer's until its archive is read
    bool named;                     // in the line typed, not found for a need
    bool needed;                    // leave_out()'s
    char archive[PKG_ARCHIVE_MAX + 1];  // the index's name for it; "": an archive on the card
    uint32_t size;
    char path[PKGAREA_PATH];        // the archive; "" until it is downloaded
    char *text;                     // its PKG, checked; NULL until then
    size_t len;
    char sig[SSHSIG_TEXT_MAX];      // its PKG.sig, as it was
    size_t sig_len;
    pkgsig_verdict_t verdict;
} coming_t;

typedef struct {
    what_t what;
    state_t state, back;            // back: where INDEX and READ_ARCHIVE go on
    bool force, take_unsigned;
    bool area_shown;                // DO_LIST: its heading
    unsigned faults, changed;
    fs_file_t lock;                 // of an area that is changed (pkgarea_lock())
    bool locked;
    files_hold_t hold;
    const fs_cred_t *who;
    pkgarea_t area;
    pkgkeys_t keys;
    char *arg[ARGS_MAX];
    unsigned args, arg_at;
    there_t *there[PKG_PLAN_MAX];
    unsigned there_n;
    there_t *libs[LIBS_MAX];        // for a home: packages of the system's with a library, as they were needed
    unsigned libs_n;
    coming_t *coming[RUN_MAX];
    unsigned coming_n, at;          // at: the one being worked on
    size_t order[PKG_PLAN_MAX], order_n;
    fs_dir_t dir;
    bool dir_open;
    // BESIDE: the archive looked for next to another, and the best so far.
    const pkg_need_t *need;
    unsigned need_at;               // NEEDS: the need looked at next
    pkg_version_t best;
    char beside[PKGAREA_PATH];
    // The index.
    http_req_t *req;
    char *index;
    size_t index_len, index_cap;
    bool index_whole;
    char url[URL_MAX + PKG_ARCHIVE_MAX + 1];
    size_t url_len;                 // of the repository's part
    uint32_t got;
    // READ_ARCHIVE and UNPACK.
    tarread_t *arc;                 // 16 KB: only for a run that opens archives (take_reader())
    bool arc_open;
    int reading;                    // READ_ARCHIVE: 0 nothing yet, 1 PKG, 2 PKG.sig
    size_t have;                    // of the text being read
    fs_file_t out;
    bool out_open, hashing;
    wc_Sha256 sha;
    pkg_file_t file;                // the entry being unpacked
    unsigned file_n;
    int64_t mtime;
    uint32_t seen[FILES_MAX / 32];
    unsigned seen_n;
    // JUDGE: the packages compared with (coming, then there), and seen[] for the files that are another's.
    unsigned other;
    bool judging;
    // FREE: the package replaced or removed. JUDGE: the PKG compared with.
    char *out_text;
    size_t out_len, out_at;
    size_t free_at;                 // FREE: in the new PKG
    bool taking;                    // RECOVER is taking arg[at] out
    pkgput_t put;
    uint64_t busy_since;            // 0: it isn't
    char path[PKGAREA_PATH];
    uint8_t buf[4096];                  // a download is written to the card a whole block at a time
    size_t gathered;                    // of a download, in buf: not yet written
} job_t;

// --- output --------------------------------------------------------------------------------------

#define NOT_FINISHED "not finished: the next 'pkg install', 'update' or 'remove' goes on with it"

#define ONLY_ROOT ": a shared library, which only root can install, for everybody"

// The same of headers, which only the file list tells.
#define HEADERS_ROOT "it brings headers for everybody, which only root can install"
#define SYSTEM_ROOT  "only root can install it: it has pages of SOS's own manual, for everybody"

#define SAY(...) pkg_say(sh, 1, "pkg: ", __VA_ARGS__, NULL)

// A reason against the run; more may follow.
#define FAULT(...) do { SAY(__VA_ARGS__); shell_job_failed(sh); j->faults++; } while (0)

static const char *version(const pkg_t *p) {
    static char v[PKG_VERSION_TEXT];
    return pkg_version_text(&p->version, v);
}

static const char *kb(uint32_t size) {
    static char v[24];
    snprintf(v, sizeof(v), "%u KB", (unsigned)((size + 1023) / 1024));
    return v;
}

// --- the end -------------------------------------------------------------------------------------

static void close_archive(job_t *j) {
    if (j->arc_open)
        tarread_close(j->arc);
    j->arc_open = false;
}

static void close_out(job_t *j) {
    if (j->out_open)
        (void)fs_close(&j->out);
    j->out_open = false;
    if (j->hashing)
        wc_Sha256Free(&j->sha);
    j->hashing = false;
}

static void close_all(job_t *j) {
    close_archive(j);
    close_out(j);
    if (j->req)
        http_close(j->req);
    j->req = NULL;
    if (j->dir_open)
        (void)fs_closedir(&j->dir);
    j->dir_open = false;
    pkgput_stop(&j->put);
}

static bool job_end(job_t *j) {
    close_all(j);
    for (unsigned i = 0; i < j->args; i++)
        heap_release(HEAP_FILES, j->arg[i]);
    for (unsigned i = 0; i < j->there_n; i++)
        heap_release(HEAP_FILES, j->there[i]);
    for (unsigned i = 0; i < j->libs_n; i++)
        heap_release(HEAP_FILES, j->libs[i]);
    for (unsigned i = 0; i < j->coming_n; i++) {
        heap_release(HEAP_FILES, j->coming[i]->text);
        heap_release(HEAP_FILES, j->coming[i]);
    }
    heap_release(HEAP_FILES, j->arc);
    heap_release(HEAP_FILES, j->index);
    heap_release(HEAP_FILES, j->out_text);
    pkgkeys_free(&j->keys);
    if (j->hold)
        files_release(j->hold);
    if (j->locked)
        (void)fs_close(&j->lock);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool changes(const job_t *j) {
    return j->what == DO_INSTALL || j->what == DO_UPDATE || j->what == DO_REMOVE;
}

// The run is over: what it left in the working directories is thrown away first, if it may have any.
static bool finish(job_t *j) {
    if (!changes(j))
        return job_end(j);
    close_all(j);
    pkgput_start(&j->put, &j->area, true);
    j->state = CLEAN;
    return true;
}

static bool give_up(shell_t *sh, job_t *j, const char *what, const char *why) {
    if (why)
        SAY(what, ": ", why);
    else
        SAY(what);
    shell_job_failed(sh);
    return finish(j);
}

// --- what there is -------------------------------------------------------------------------------

static const pkg_t *installed(const job_t *j, const char *name) {
    for (unsigned i = 0; i < j->there_n; i++)
        if (!strcmp(j->there[i]->pkg.name, name))
            return &j->there[i]->pkg;
    return NULL;
}

// What only root installs, whole: why, or NULL.
static const char *for_root(const coming_t *c) {
    pkg_file_t f;
    for (size_t at = 0; pkg_next_file(c->text, c->len, &at, &f);)
        if (!strncmp(f.path, "include/", 8))
            return HEADERS_ROOT;
        else if (pkg_path_system(f.path))
            return SYSTEM_ROOT;
    return NULL;
}

// A home is complete in itself but for shared libraries: those are the system's, and a program needs the one that is there.
static bool from_system(const job_t *j, const char *name) {
    return !j->area.pages && pkg_name_library(name);
}

// What meets a need for `name`, of all that is installed: for a library in a home find_library() has looked before.
static const pkg_t *there_for(const job_t *j, const char *name) {
    for (unsigned i = 0; from_system(j, name) && i < j->libs_n; i++)
        if (!strcmp(j->libs[i]->pkg.name, name))
            return &j->libs[i]->pkg;
    return installed(j, name);
}

// The system's package `name`, into libs[]. Not there, or not to be read: none, the latter said.
static __attribute__((noinline)) void find_library(shell_t *sh, job_t *j, const char *name) {
    if (!from_system(j, name) || there_for(j, name))
        return;
    there_t *t = j->libs_n < LIBS_MAX ? heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*t)) : NULL;
    if (!t) {
        FAULT(j->libs_n < LIBS_MAX ? "out of memory" : "too many shared libraries");
        return;
    }
    pkgarea_t system;
    size_t len;
    const char *why;
    bool may_pass;
    pkgarea_system(&system, j->who);
    char *text = pkgarea_pkg(&system, name, &len, &t->pkg, &why, &may_pass);
    bool found = text != NULL;
    heap_release(HEAP_FILES, text);
    if (found) {
        j->libs[j->libs_n++] = t;
        return;
    }
    heap_release(HEAP_FILES, t);
    if (why)
        SAY(system.top, "/apps/", name, "/PKG: ", why);
}

static coming_t *to_come(const job_t *j, const char *name) {
    for (unsigned i = 0; i < j->coming_n; i++)
        if (!strcmp(j->coming[i]->pkg.name, name))
            return j->coming[i];
    return NULL;
}

static coming_t *new_coming(shell_t *sh, job_t *j) {
    if (j->coming_n == RUN_MAX) {
        FAULT("too many packages at once");
        return NULL;
    }
    coming_t *c = heap_zalloc_in(HEAP_FILES, HEAP_BULK, sizeof(*c));
    if (c)
        j->coming[j->coming_n++] = c;
    else
        FAULT("out of memory");
    return c;
}

static void show_needs(shell_t *sh, const pkg_t *p) {
    char v[PKG_VERSION_TEXT];
    for (unsigned i = 0; i < p->needs_n; i++) {
        const pkg_need_t *n = &p->needs[i];
        bool any = !n->least.part[0] && !n->least.part[1] && !n->least.part[2];
        pkg_say(sh, 0, "needs:    ", n->name, any ? "" : " >= ", any ? "" : pkg_version_text(&n->least, v), NULL);
    }
}

static void show_signer(shell_t *sh, const pkgsig_verdict_t *v) {
    static const char *const words[] = {"signed:   by ", "signed:   no", "signed:   by a key that isn't trusted, ",
                                        "signed:   wrongly: "};
    pkg_say(sh, 0, words[v->is], v->is == PKGSIG_BAD ? v->why : v->by, NULL);
}

static void show(shell_t *sh, const pkg_t *p, const pkgsig_verdict_t *v) {
    char files[16];
    snprintf(files, sizeof(files), "%u", p->files);
    pkg_say(sh, 0, "name:     ", p->name, NULL);
    pkg_say(sh, 0, "version:  ", version(p), NULL);
    if (p->about[0])
        pkg_say(sh, 0, "about:    ", p->about, NULL);
    show_needs(sh, p);
    if (p->psram)
        pkg_say(sh, 0, "board:    one with PSRAM", NULL);
    pkg_say(sh, 0, "files:    ", files, NULL);
    show_signer(sh, v);
}

// A line of `pkg list` or `pkg available`: "foil             1.2.0    2D airfoil analysis  [note]".
static void show_line(shell_t *sh, const pkg_t *p, const char *note) {
    char head[PKG_NAME_MAX + PKG_VERSION_TEXT + 16];
    snprintf(head, sizeof(head), "%-16s %-8s ", p->name, version(p));
    pkg_say(sh, 0, head, p->about, note ? "  [" : "", note ? note : "", note ? "]" : "", NULL);
}

// The signature of the package installed as `name`, whose PKG is `text`.
static __attribute__((noinline)) void judge_installed(job_t *j, const char *name, const char *text, size_t len,
                                                       pkgsig_verdict_t *v) {
    char rest[PKG_NAME_MAX + 10];
    fs_err_t err;
    size_t n;
    snprintf(rest, sizeof(rest), "%s/PKG.sig", name);
    char *sig = pkgarea_read(j->who, pkgarea_path(&j->area, j->path, "apps/", rest), SSHSIG_TEXT_MAX, &n, &err);
    pkgkeys_judge(&j->keys, sig, sig ? n : 0, text, len, v);
    if (!sig && err != FS_NOENT) {
        v->is = PKGSIG_BAD;
        v->why = fs_strerror(err);
    }
    heap_release(HEAP_FILES, sig);
}

static void show_installed(shell_t *sh, job_t *j, const pkg_t *p, const char *text, size_t len) {
    pkgsig_verdict_t v;
    judge_installed(j, p->name, text, len, &v);
    if (j->what == DO_INFO) {
        pkg_say(sh, 0, "in:       ", j->area.top, "/apps/", p->name, NULL);
        show(sh, p, &v);
        return;
    }
    if (!j->area_shown)
        pkg_say(sh, 0, j->area.pages ? "the system's:" : "yours:", NULL);
    j->area_shown = true;
    show_line(sh, p, v.is == PKGSIG_GOOD ? NULL : v.is == PKGSIG_NONE ? "not signed" :
              v.is == PKGSIG_UNKNOWN ? "signed by a key that isn't trusted" : "bad signature");
    j->changed++;
}

static bool start_scan(shell_t *sh, job_t *j) {
    j->state = SCAN;
    fs_err_t err = fs_opendir(&j->dir, j->who, pkgarea_path(&j->area, j->path, "apps", ""));
    j->dir_open = err == FS_OK;
    return err == FS_OK || err == FS_NOENT || err == FS_NOPATH ? true
                                                               : give_up(sh, j, j->path, fs_strerror(err));
}

static bool scanned(shell_t *sh, job_t *j) {
    if (j->dir_open)
        (void)fs_closedir(&j->dir);
    j->dir_open = false;
    if (changes(j) || j->arg_at) {              // arg_at: `info <archive>`, which looks for its needs
        j->state = CHOOSE;
        return true;
    }
    if (!j->area.pages) {                       // a user's own, then the system's
        pkgarea_system(&j->area, j->who);
        j->area_shown = false;
        return start_scan(sh, j);
    }
    if (j->what == DO_INFO)
        return give_up(sh, j, j->arg[0], "not installed");
    if (!j->changed)
        shell_eprintf(sh, "no packages\n");
    return job_end(j);
}

// One entry of the area's apps/.
static bool scan(shell_t *sh, job_t *j) {
    fs_stat_t *st = &j->put.st;
    if (!j->dir_open)
        return scanned(sh, j);
    fs_err_t err = fs_readdir(&j->dir, st);
    if (err != FS_OK)
        return give_up(sh, j, "reading the packages", fs_strerror(err));
    if (!st->name[0])
        return scanned(sh, j);
    if (st->kind != FS_KIND_DIR || !pkg_name_ok(st->name) ||
        (j->what == DO_INFO && !j->arg_at && strcmp(st->name, j->arg[0]) != 0))
        return true;
    char name[PKG_NAME_MAX + 1];
    strcpy(name, st->name);
    there_t *t = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*t));
    if (!t)
        return give_up(sh, j, "out of memory", NULL);
    size_t len;
    const char *why;
    bool done = false, keep = false, may_pass;
    char *text = pkgarea_pkg(&j->area, name, &len, &t->pkg, &why, &may_pass);
    if (may_pass && changes(j)) {               // what it needs isn't known: nothing is changed
        heap_release(HEAP_FILES, t);
        return give_up(sh, j, name, why);
    }
    if (!text) {
        // An app put there by hand has no PKG, and is none of pkg's business; a damaged one is said.
        if (why)
            SAY(j->area.top, "/apps/", name, "/PKG: ", why, "; passed over");
    } else if (!changes(j) && !j->arg_at) {
        show_installed(sh, j, &t->pkg, text, len);
        done = j->what == DO_INFO;
    } else if (!(keep = j->there_n < PKG_PLAN_MAX)) {
        FAULT("too many packages installed");
    }
    heap_release(HEAP_FILES, text);
    if (keep)
        j->there[j->there_n++] = t;
    else
        heap_release(HEAP_FILES, t);
    if (done)
        return job_end(j);
    return j->faults ? finish(j) : true;
}

// --- downloads -----------------------------------------------------------------------------------

// The repository's URL, checked, with a '/' at its end.
static const char *repository(job_t *j) {
    fs_err_t err;
    size_t len;
    char *own = pkgarea_read(j->who, CARD_PKG_SOURCE, URL_MAX, &len, &err);
    if (!own && err != FS_NOENT && err != FS_NOPATH)
        return fs_strerror(err);
    const char *url = own ? own : PKG_REPOSITORY;
    size_t n = strcspn(url, "\r\n");
    bool ok = n > 8 && n < URL_MAX && !strncmp(url, "https://", 8);
    for (size_t i = 0; ok && i < n; i++)
        ok = url[i] > ' ' && url[i] < 0x7f && url[i] != '?' && url[i] != '#';
    if (ok) {
        memcpy(j->url, url, n);
        if (j->url[n - 1] != '/')
            j->url[n++] = '/';
        j->url[n] = '\0';
        j->url_len = n;
    }
    heap_release(HEAP_FILES, own);
    return ok ? NULL : "not an https:// address";
}

static bool ask_for(shell_t *sh, job_t *j, const char *file) {
    if (!j->url_len) {
        const char *why = repository(j);
        if (why)
            return give_up(sh, j, CARD_PKG_SOURCE, why);
    }
    snprintf(j->url + j->url_len, sizeof(j->url) - j->url_len, "%s", file);
    j->got = 0;
    j->gathered = 0;
    const char *err = "failed";
    j->req = http_start(&(http_opts_t){.method = "GET", .url = j->url, .root = shell_is_root(sh)}, &err);
    return j->req ? true : give_up(sh, j, j->url, err);
}

// What came of the answer's body, in j->buf after the j->gathered bytes there: > 0 bytes, 0 none yet (the step
// ends, and waits), -1 its end, -2 it failed, and that is said.
static int body(shell_t *sh, job_t *j) {
    http_state_t s = http_poll(j->req);
    if (s != HTTP_FAILED && s < HTTP_BODY)
        return 0;
    int status = s == HTTP_FAILED ? 0 : http_response(j->req)->status;
    if (status && status != 200) {
        char text[24];
        snprintf(text, sizeof(text), "HTTP %d", status);
        SAY(j->url, ": ", text);
        return -2;
    }
    int n = s == HTTP_FAILED ? -1 : http_read(j->req, j->buf + j->gathered, sizeof(j->buf) - j->gathered);
    if (n < 0 && (s == HTTP_FAILED || http_poll(j->req) != HTTP_DONE)) {
        SAY(j->url, ": ", http_error(j->req));
        return -2;
    }
    return n < 0 ? -1 : n;
}

static void answered(job_t *j) {
    http_close(j->req);
    j->req = NULL;
}

// Every block is read once, so that a damaged index is refused whole.
static const char *check_index(job_t *j, unsigned *line) {
    size_t at = 0;
    const char *why = NULL;
    pkg_offer_t *o = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*o));
    if (!o)
        return "out of memory";
    *line = 0;
    while (pkg_next_offer(j->index, j->index_len, &at, line, o, &why))
        ;
    heap_release(HEAP_FILES, o);
    return why;
}

static bool index_step(shell_t *sh, job_t *j, uint32_t *wait) {
    if (!j->req)
        return ask_for(sh, j, "index");
    int n = body(sh, j);
    if (n == -2) {
        shell_job_failed(sh);
        return finish(j);
    }
    *wait = n == 0 ? WAKE_NET : 0;
    if (n >= 0) {
        if (j->index_len + (size_t)n > INDEX_MAX)
            return give_up(sh, j, j->url, "too long for an index");
        if (j->index_len + (size_t)n > j->index_cap) {
            size_t cap = j->index_cap ? 2 * j->index_cap : 4096;
            char *more = heap_realloc_in(HEAP_FILES, HEAP_BULK, j->index, cap);
            if (!more)
                return give_up(sh, j, "the index", "out of memory");
            j->index = more;
            j->index_cap = cap;
        }
        if (n)
            memcpy(j->index + j->index_len, j->buf, (size_t)n);
        j->index_len += (size_t)n;
        return true;
    }
    answered(j);
    unsigned line = 0;
    const char *why = check_index(j, &line);
    if (why) {
        char at[24];
        snprintf(at, sizeof(at), " line %u: ", line);
        SAY(j->url, at, why);
        shell_job_failed(sh);
        return finish(j);
    }
    j->index_whole = true;
    j->at = 0;
    j->state = j->back;
    return true;
}

// The index's newest `name`, into *o. False if it has none.
static bool newest(const job_t *j, const char *name, pkg_offer_t *o, pkg_offer_t *scratch) {
    size_t at = 0;
    unsigned line = 0;
    const char *why;
    bool found = false;
    while (pkg_next_offer(j->index, j->index_len, &at, &line, scratch, &why))
        if (!strcmp(scratch->pkg.name, name) &&
            (!found || pkg_version_cmp(&scratch->pkg.version, &o->pkg.version) > 0)) {
            *o = *scratch;
            found = true;
        }
    return found;
}

typedef enum { OFFER_NONE, OFFER_OLD, OFFER_TAKEN } offer_result_t;

// The index's newest `name` put with those to come, unless it is older than `least` (NULL: any), or not newer
// than `than` (NULL: any).
static offer_result_t take_offer(shell_t *sh, job_t *j, const char *name, const pkg_version_t *least,
                                 const pkg_version_t *than) {
    pkg_offer_t *o = heap_alloc_in(HEAP_FILES, HEAP_BULK, 2 * sizeof(*o));
    if (!o) {
        FAULT("out of memory");
        return OFFER_NONE;
    }
    offer_result_t r = newest(j, name, o, o + 1) ? OFFER_TAKEN : OFFER_NONE;
    if (r == OFFER_TAKEN && ((least && pkg_version_cmp(&o->pkg.version, least) < 0) ||
                             (than && pkg_version_cmp(&o->pkg.version, than) <= 0)))
        r = OFFER_OLD;
    coming_t *c = r == OFFER_TAKEN ? new_coming(sh, j) : NULL;
    if (c) {
        c->pkg = o->pkg;
        strcpy(c->archive, o->archive);
        c->size = o->size;
        SAY("to download: ", name, " ", version(&c->pkg), ", ", kb(c->size));
    }
    heap_release(HEAP_FILES, o);
    return r;
}

// What was gathered of the download goes to the card. Not each piece as it comes (1 KB at most): small ones
// lie across sectors, and each costs several writes.
static fs_err_t get_write(job_t *j) {
    size_t put, n = j->gathered;
    j->gathered = 0;
    return n ? fs_write(&j->out, j->buf, n, &put) : FS_OK;
}

// The download of the package being checked, into .get.
static bool get_step(shell_t *sh, job_t *j, uint32_t *wait) {
    coming_t *c = j->coming[j->at];
    char rest[PKG_ARCHIVE_MAX + 6];
    snprintf(rest, sizeof(rest), ".get/%s", c->archive);
    if (!j->req) {
        fs_err_t err = files_make_dirs(j->who, pkgarea_path(&j->area, j->path, "apps", ""), true);
        if (err == FS_OK) {
            err = fs_mkdir_flags(j->who, pkgarea_path(&j->area, j->path, "apps/", ".get"), FS_O_PRIVATE);
            err = err == FS_EXIST ? FS_OK : err;
        }
        if (err == FS_OK)
            err = fs_open(&j->out, j->who, pkgarea_path(&j->area, j->path, "apps/", rest),
                          FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
        j->out_open = err == FS_OK;
        if (err != FS_OK)
            return give_up(sh, j, j->path, fs_strerror(err));
        return ask_for(sh, j, c->archive);
    }
    int n = body(sh, j);
    if (n == -2) {
        shell_job_failed(sh);
        return finish(j);
    }
    *wait = n == 0 ? WAKE_NET : 0;
    if (n > 0) {
        if (j->got + (uint32_t)n > c->size)
            return give_up(sh, j, c->archive, "longer than the index says");
        j->got += (uint32_t)n;
        j->gathered += (size_t)n;
        fs_err_t err = j->gathered == sizeof(j->buf) ? get_write(j) : FS_OK;
        return err == FS_OK ? true : give_up(sh, j, c->archive, fs_strerror(err));
    }
    if (n == 0)
        return true;
    answered(j);
    fs_err_t wrote = get_write(j), err = fs_close(&j->out);
    j->out_open = false;
    if (wrote != FS_OK || err != FS_OK)
        return give_up(sh, j, c->archive, fs_strerror(wrote != FS_OK ? wrote : err));
    if (j->got != c->size)
        return give_up(sh, j, c->archive, "shorter than the index says");
    pkgarea_path(&j->area, c->path, "apps/", rest);
    j->state = CHECK;
    return true;
}

// --- choosing ------------------------------------------------------------------------------------

static bool is_archive(const char *arg) {
    size_t n = strlen(arg);
    return strchr(arg, '/') || (n > 4 && (!strcmp(arg + n - 4, ".tgz") || !strcmp(arg + n - 4, ".tar")));
}

static bool need_index(job_t *j) {
    if (j->index_whole)
        return false;
    j->back = j->state;
    j->state = INDEX;
    return true;
}

static void choose_archive(shell_t *sh, job_t *j, const char *arg) {
    coming_t *c = new_coming(sh, j);
    if (!c)
        return;
    c->named = true;
    if (!path_resolve(sh->cwd, arg, c->path, sizeof(c->path)))
        FAULT(arg, ": path too long");
}

// The next of what was named; with none named, `update` takes every package installed.
static bool choose(shell_t *sh, job_t *j) {
    if (j->what == DO_REMOVE) {
        j->state = JUDGE;
        return true;
    }
    unsigned n = j->args ? j->args : j->there_n;
    if (j->what == DO_INFO)
        j->arg_at = 0;
    if (j->arg_at < n) {
        const char *arg = j->args ? j->arg[j->arg_at] : j->there[j->arg_at]->pkg.name;
        if (j->what != DO_UPDATE && is_archive(arg)) {
            choose_archive(sh, j, arg);
            j->arg_at++;
            if (j->what == DO_INFO)
                j->state = CHECK;
            return true;
        }
        if (from_system(j, arg)) {
            FAULT(arg, ONLY_ROOT);
            j->arg_at++;
            return true;
        }
        if (need_index(j))
            return true;
        const pkg_t *have = installed(j, arg);
        if (j->what == DO_UPDATE && !have)
            FAULT(arg, ": not installed");
        else if (!to_come(j, arg) &&
                 take_offer(sh, j, arg, NULL, j->what == DO_UPDATE ? &have->version : NULL) == OFFER_NONE &&
                 (j->what == DO_INSTALL || j->args))
            FAULT(arg, ": the repository has no such package");
        coming_t *c = to_come(j, arg);
        if (c)
            c->named = true;
        j->arg_at++;
        return true;
    }
    if (j->faults)
        return finish(j);
    if (!j->coming_n) {
        shell_eprintf(sh, "nothing newer\n");
        return finish(j);
    }
    // What they need, as the index has it: so that all there is to download is said before it starts.
    j->at = 0;
    j->state = NEEDS;
    return true;
}

// Whether `need` is met by what will be there; a package whose archive isn't read yet may have it still.
static bool met(const job_t *j, const pkg_need_t *need) {
    const pkg_t *have = there_for(j, need->name);
    return to_come(j, need->name) || (have && pkg_version_cmp(&have->version, &need->least) >= 0);
}

static bool needs_it(const pkg_t *p, const char *name) {
    for (unsigned i = 0; i < p->needs_n; i++)
        if (!strcmp(p->needs[i].name, name))
            return true;
    return false;
}

// Whether `p` needs `name` and what is installed won't do.
static bool wants(const job_t *j, const pkg_t *p, const char *name) {
    const pkg_t *have = there_for(j, name);
    for (unsigned i = 0; i < p->needs_n; i++)
        if (!strcmp(p->needs[i].name, name) && (!have || pkg_version_cmp(&have->version, &p->needs[i].least) < 0))
            return true;
    return false;
}

// Every PKG is read: what only the index said was needed, or needed newer, is left out.
static void leave_out(shell_t *sh, job_t *j) {
    for (unsigned i = 0; i < j->coming_n; i++)
        j->coming[i]->needed = j->coming[i]->named;
    for (bool more = true; more;) {
        more = false;
        for (unsigned i = 0; i < j->coming_n; i++)
            for (unsigned k = 0; j->coming[i]->needed && k < j->coming_n; k++)
                if (!j->coming[k]->needed && wants(j, &j->coming[i]->pkg, j->coming[k]->pkg.name))
                    j->coming[k]->needed = more = true;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < j->coming_n; i++) {
        coming_t *c = j->coming[i];
        if (c->needed) {
            j->coming[n++] = c;
            continue;
        }
        SAY(c->pkg.name, ": not needed after all, left out");
        heap_release(HEAP_FILES, c->text);
        heap_release(HEAP_FILES, c);
    }
    j->coming_n = n;
}

// "irc needs libc >= 1.2.0, the system has 1.1.0: 'pkg update libc' as root"
static void say_library(shell_t *sh, job_t *j, const char *who, const pkg_need_t *need) {
    const pkg_t *have = there_for(j, need->name);
    char least[PKG_VERSION_TEXT];
    pkg_version_text(&need->least, least);
    bool any = !strcmp(least, "0.0.0");
    FAULT(who, " needs ", need->name, any ? "" : " >= ", any ? "" : least, have ? ", the system has " : ", which only root can install",
          have ? version(have) : "", have ? ": 'pkg update " : ": 'pkg install ", need->name, "' as root");
}

// The needs of j->coming[j->at], then the next one's. New ones go behind, so they are looked at too.
static bool needs(shell_t *sh, job_t *j) {
    if (j->at == j->coming_n) {
        if (j->faults)
            return finish(j);
        j->at = 0;
        j->state = CHECK;
        for (unsigned i = 0; i < j->coming_n; i++)
            if (!j->coming[i]->text)
                return true;
        leave_out(sh, j);
        j->state = JUDGE;
        return true;
    }
    const coming_t *c = j->coming[j->at];
    if (j->need_at == c->pkg.needs_n) {
        j->need_at = 0;
        j->at++;
        return true;
    }
    j->need = &c->pkg.needs[j->need_at++];
    find_library(sh, j, j->need->name);
    if (met(j, j->need))
        return true;
    if (from_system(j, j->need->name))
        say_library(sh, j, c->pkg.name, j->need);
    else if (c->archive[0])
        (void)take_offer(sh, j, j->need->name, &j->need->least, NULL);      // none: JUDGE says it
    else
        j->state = BESIDE;
    return true;
}

// "<name>-<version>.tgz" for the package looked for, at least as new as needed and newer than the best so far.
static void consider(job_t *j, const char *name) {
    size_t n = strlen(j->need->name), len = strlen(name);
    pkg_version_t v;
    if (len <= n + 5 || strncmp(name, j->need->name, n) != 0 || name[n] != '-' ||
        strcmp(name + len - 4, ".tgz") != 0 || !pkg_version_read(name + n + 1, len - n - 5, &v) ||
        pkg_version_cmp(&v, &j->need->least) < 0 || (j->beside[0] && pkg_version_cmp(&v, &j->best) <= 0))
        return;
    const char *dir = j->coming[j->at]->path;
    int up_to = (int)(strrchr(dir, '/') - dir);
    if (snprintf(j->beside, sizeof(j->beside), "%.*s/%s", up_to, dir, name) >= (int)sizeof(j->beside))
        j->beside[0] = '\0';
    j->best = v;
}

// The directory of the archive that needs it, an entry a call.
static bool beside(shell_t *sh, job_t *j) {
    fs_stat_t *st = &j->put.st;
    if (!j->dir_open) {
        const char *of = j->coming[j->at]->path;
        size_t n = (size_t)(strrchr(of, '/') - of);
        memcpy(j->path, of, n ? n : 1);
        j->path[n ? n : 1] = '\0';
        j->beside[0] = '\0';
        j->dir_open = fs_opendir(&j->dir, j->who, j->path) == FS_OK;
        if (!j->dir_open)
            j->state = NEEDS;       // it can't be listed: the need stays unmet, and JUDGE says so
        return true;
    }
    if (fs_readdir(&j->dir, st) == FS_OK && st->name[0]) {
        if (st->kind == FS_KIND_FILE)
            consider(j, st->name);
        return true;
    }
    (void)fs_closedir(&j->dir);
    j->dir_open = false;
    j->state = NEEDS;
    if (j->beside[0]) {
        coming_t *c = new_coming(sh, j);
        if (c) {
            strcpy(c->path, j->beside);
            strcpy(c->pkg.name, j->need->name);     // until its PKG is read
            c->pkg.version = j->best;
            SAY("needed: ", j->beside);
        }
    }
    return true;
}

// --- checking an archive -------------------------------------------------------------------------

static bool open_archive(shell_t *sh, job_t *j, const coming_t *c) {
    memset(j->arc, 0, sizeof(*j->arc));
    j->arc_open = tarread_open(sh, j->arc, "pkg", j->who, c->path, c->path);
    if (j->arc_open)
        return true;
    shell_job_failed(sh);
    return finish(j);
}

// The package at j->at refused; the others are still looked at, and then CHECK ends the run.
static bool refuse_archive(shell_t *sh, job_t *j, const char *why) {
    FAULT(j->coming[j->at]->path, ": ", why);
    close_archive(j);
    j->at++;
    j->state = CHECK;
    return true;
}

static bool read_whole(shell_t *sh, job_t *j) {
    coming_t *c = j->coming[j->at];
    close_archive(j);
    pkg_t *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*p));
    if (!p)
        return give_up(sh, j, "out of memory", NULL);
    unsigned line;
    char bad[80];
    const char *why = pkg_read(c->text, c->len, p, &line);
    if (why) {
        snprintf(bad, sizeof(bad), "PKG line %u: %s", line, why);
        why = bad;
    } else if (strncmp(j->file.path + 5, p->name, strlen(p->name)) != 0 ||
               strcmp(j->file.path + 5 + strlen(p->name), "/PKG") != 0) {
        why = "its PKG has another name than its directory";
    } else if (c->pkg.name[0] &&
               (strcmp(c->pkg.name, p->name) != 0 || pkg_version_cmp(&c->pkg.version, &p->version) != 0)) {
        why = c->archive[0] ? "not the package the index says" : "not the package its name says";
    } else {
        c->pkg = *p;
    }
    heap_release(HEAP_FILES, p);
    if (why)
        return refuse_archive(sh, j, why);
    pkgkeys_judge(&j->keys, c->sig, c->sig_len, c->text, c->len, &c->verdict);
    if (j->what == DO_INFO) {
        show(sh, &c->pkg, &c->verdict);
        for (unsigned i = 0; i < c->pkg.needs_n; i++) {
            const pkg_need_t *need = &c->pkg.needs[i];
            find_library(sh, j, need->name);
            if (!met(j, need))
                pkg_say(sh, 0, "missing:  ", need->name, from_system(j, need->name) ? " (only root can install it)" : "", NULL);
        }
        return finish(j);
    }
    const pkgsig_verdict_t *v = &c->verdict;
    if (v->is == PKGSIG_BAD)
        return refuse_archive(sh, j, v->why);
    if (from_system(j, c->pkg.name))
        return refuse_archive(sh, j, &ONLY_ROOT[2]);
    const char *roots = j->area.pages ? NULL : for_root(c);
    if (roots)
        return refuse_archive(sh, j, roots);
    if (v->is != PKGSIG_GOOD) {
        // Not what was found beside it: whoever can write there would choose what is installed.
        bool may = j->take_unsigned && c->named && !c->archive[0];
        const char *hint = c->archive[0] ? "" : !c->named ? " (--unsigned takes only what is named)" :
                           v->is == PKGSIG_NONE ? " (--unsigned takes it)" : " (see 'man pkg')";
        const char *what = v->is == PKGSIG_NONE ? "not signed" : "signed by a key that isn't trusted, ";
        if (may)
            SAY(c->pkg.name, " ", version(&c->pkg), ": ", what, v->by);
        else
            FAULT(c->path, ": ", what, v->by, hint);
    }
    j->at++;
    j->state = CHECK;
    return true;
}

static bool data_piece(shell_t *sh, job_t *j) {
    coming_t *c = j->coming[j->at];
    size_t n = j->arc->tar.data_len;
    if (j->reading == 1)
        memcpy(c->text + j->have, j->arc->tar.data, n);
    else if (j->reading == 2)
        memcpy(c->sig + j->have, j->arc->tar.data, n);
    j->have += n;
    if (j->reading == 2 && j->have == c->sig_len)
        return read_whole(sh, j);
    return true;
}

// The archive's first two files: PKG, then its signature if it has one. What a tar puts before them as
// directories is passed over.
static bool header(shell_t *sh, job_t *j) {
    coming_t *c = j->coming[j->at];
    const tar_entry_t *e = &j->arc->tar.entry;
    char name[PKG_PATH_MAX + 1];
    bool stripped;
    if (!e->refused && e->kind == TAR_DIR)
        return true;
    if (e->refused || e->kind != TAR_FILE || tar_name_clean(e->name, name, sizeof(name), &stripped) != NULL)
        name[0] = '\0';
    if (j->reading) {                           // the second: PKG's name with ".sig" behind it, or not signed
        size_t n = strlen(j->file.path);
        if (strncmp(name, j->file.path, n) != 0 || strcmp(name + n, ".sig") != 0)
            return read_whole(sh, j);
        if (!e->size || e->size > sizeof(c->sig))
            return refuse_archive(sh, j, "its PKG.sig isn't a signature");
        c->sig_len = (size_t)e->size;
        j->reading = 2;
        j->have = 0;
        return true;
    }
    size_t n = strlen(name);
    if (n < 10 || strncmp(name, "apps/", 5) != 0 || strcmp(name + n - 4, "/PKG") != 0)
        return refuse_archive(sh, j, "not a package: its first file isn't apps/<name>/PKG");
    if (!e->size || e->size > PKG_TEXT_MAX)
        return refuse_archive(sh, j, e->size ? "its PKG is too long" : "its PKG is empty");
    strcpy(j->file.path, name);
    c->len = (size_t)e->size;
    c->text = heap_alloc_in(HEAP_FILES, HEAP_BULK, c->len + 1);
    if (!c->text)
        return refuse_archive(sh, j, "out of memory");
    c->text[c->len] = '\0';
    j->reading = 1;
    j->have = 0;
    return true;
}

static bool read_archive(shell_t *sh, job_t *j, uint32_t *wait) {
    coming_t *c = j->coming[j->at];
    j->arc->writing = false;
    switch (tarread_step(sh, j->arc)) {
    case TARREAD_ENTRY:
        return header(sh, j);
    case TARREAD_DATA:
        return data_piece(sh, j);
    case TARREAD_END:
        return j->reading == 1 && j->have == c->len ? read_whole(sh, j)
                                                    : refuse_archive(sh, j, "not a package: it is empty");
    case TARREAD_FAILED:
        return refuse_archive(sh, j, j->arc->error);
    case TARREAD_DECODING:
        *wait = WAKE_CORE1;
        return true;
    default:
        return true;
    }
}

static bool check(shell_t *sh, job_t *j) {
    if (j->at == j->coming_n) {
        if (j->faults)
            return finish(j);
        j->at = 0;
        j->state = NEEDS;
        return true;
    }
    coming_t *c = j->coming[j->at];
    if (c->text) {
        j->at++;
        return true;
    }
    if (!c->path[0]) {
        j->state = GET;
        return true;
    }
    j->reading = 0;
    j->state = READ_ARCHIVE;
    return open_archive(sh, j, c);
}

// --- judging -------------------------------------------------------------------------------------

typedef struct {
    shell_t *sh;
    job_t *j;
} saying_t;

static void say_fault(void *ctx, const pkg_fault_t *f) {
    shell_t *sh = ((saying_t *)ctx)->sh;
    job_t *j = ((saying_t *)ctx)->j;
    char least[PKG_VERSION_TEXT];
    if (f->need)
        pkg_version_text(&f->need->least, least);
    switch (f->kind) {
    case PKG_NEED_MISSING:
        FAULT(f->who->name, " needs ", f->need->name,
              strcmp(least, "0.0.0") ? " >= " : "", strcmp(least, "0.0.0") ? least : "",
              j->what == DO_REMOVE ? "" : j->area.pages ? ", which isn't installed" : ", which you haven't installed");
        break;
    case PKG_NEED_OLD:
        FAULT(f->who->name, " needs ", f->need->name, " >= ", least, ", and it would be ", version(f->have));
        break;
    case PKG_CIRCLE:
        FAULT(f->who->name, ": in a circle of packages that need each other");
        break;
    case PKG_TWICE:
        FAULT(f->who->name, ": given twice");
        break;
    case PKG_TOO_MANY:
        FAULT("too many packages");
        break;
    }
}

static __attribute__((noinline)) fs_err_t is_there(const job_t *j, const char *path) {
    fs_stat_t st;
    return fs_stat(j->who, path, &st);
}

static bool lists(const char *text, size_t len, const char *path) {
    pkg_file_t f;
    for (size_t at = 0; pkg_next_file(text, len, &at, &f);)
        if (!strcmp(f.path, path))
            return true;
    return false;
}

static bool outside(const job_t *j, const pkg_file_t *f) {
    return pkg_path_outside(f->path) && pkgarea_takes(&j->area, f->path);
}

static void drop_text(job_t *j) {
    heap_release(HEAP_FILES, j->out_text);
    j->out_text = NULL;
    j->out_at = 0;
    j->file_n = 0;
}

// The PKG of the package `name` here into out_text. False if it can't be read, said.
static bool load_text(shell_t *sh, job_t *j, const char *name) {
    pkg_t *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*p));
    const char *why = "out of memory";
    bool may_pass;
    drop_text(j);
    if (p)
        j->out_text = pkgarea_pkg(&j->area, name, &j->out_len, p, &why, &may_pass);
    heap_release(HEAP_FILES, p);
    if (!j->out_text)
        FAULT(name, ": ", why ? why : "not installed any more");
    return j->out_text != NULL;
}

// Whether two packages can't have both: the same file, or a file where the other has a directory (headers alone have any).
static bool clash(const char *text, size_t len, const char *path) {
    pkg_file_t f;
    if (path[0] != 'i')
        return lists(text, len, path);
    const size_t n = strlen(path);
    for (size_t at = 0; pkg_next_file(text, len, &at, &f);) {
        const size_t m = strlen(f.path), least = m < n ? m : n;
        if (!strncmp(f.path, path, least) && (m == n || (m > n ? f.path : path)[least] == '/'))
            return true;
    }
    return false;
}

// The launchers, pages and headers of `c` that another package has, whether they are there or not: the two would take them from
// each other. One that gives a file up in this very run counts too, as the two could be put in place in either order.
// A package begun, or a file compared, a call: two long lists take a while.
static void judge_others(shell_t *sh, job_t *j, const coming_t *c) {
    bool comes = j->other < j->coming_n;
    const pkg_t *other = comes ? &j->coming[j->other]->pkg : &j->there[j->other - j->coming_n]->pkg;
    if (!strcmp(other->name, c->pkg.name) || (!comes && !j->out_text && !load_text(sh, j, other->name))) {
        j->other++;
        return;
    }
    const char *text = comes ? j->coming[j->other]->text : j->out_text;
    size_t len = comes ? j->coming[j->other]->len : j->out_len;
    pkg_file_t f;
    while (pkg_next_file(c->text, c->len, &j->out_at, &f)) {
        unsigned n = j->file_n++;
        if (!outside(j, &f) || j->seen[n / 32] >> (n % 32) & 1)
            continue;
        if (!clash(text, len, f.path))
            return;
        j->seen[n / 32] |= 1u << (n % 32);
        FAULT(c->pkg.name, ": ", f.path, " is ", other->name, "'s");
        return;
    }
    drop_text(j);
    j->other++;
}

static __attribute__((noinline)) fs_err_t kind_of(const job_t *j, const char *path, uint8_t *kind) {
    fs_stat_t st;
    fs_err_t err = fs_stat(j->who, path, &st);
    *kind = st.kind;
    return err;
}

// What else is in the way, a launcher or page a call; out_text is the version there, if there is one.
static bool judge_files(shell_t *sh, job_t *j, const coming_t *c) {
    const char *name = c->pkg.name;
    pkg_file_t f;
    uint8_t kind;
    do {
        if (!pkg_next_file(c->text, c->len, &j->out_at, &f))
            return false;
        j->file_n++;
    } while (!outside(j, &f));
    unsigned n = j->file_n - 1;
    if (!strncmp(f.path, "bin/", 4) && !strcmp(f.path + 4, "pkg") && strcmp(name, "base") != 0) {
        FAULT(name, ": pkg is a command that only the package base may have");
        return true;
    }
    if (!strncmp(f.path, "bin/", 4) && pkg_name_sos_only(f.path + 4)) {
        FAULT(name, ": ", f.path + 4, " is a command that only SOS itself may have");
        return true;
    }
    fs_err_t err = kind_of(j, pkgarea_path(&j->area, j->path, f.path, ""), &kind);
    if (err == FS_NOENT || err == FS_NOPATH)
        return true;
    if (err != FS_OK)
        FAULT(name, ": ", j->path, ": ", fs_strerror(err));
    else if (kind == FS_KIND_DIR)               // a rename couldn't replace it
        FAULT(name, ": ", j->path, " is a directory");
    else if (!j->force && !(j->seen[n / 32] >> (n % 32) & 1) &&
             !(j->out_text && lists(j->out_text, j->out_len, f.path)))
        FAULT(name, ": ", j->path, " is there and no package's (-f replaces it)");
    return true;
}

// A library never goes away by an update: programs of others may need it, in homes too. A new number in its name is a new package's.
static void judge_libraries(shell_t *sh, job_t *j, const coming_t *c) {
    pkg_file_t f;
    for (size_t at = 0; j->out_text && pkg_next_file(j->out_text, j->out_len, &at, &f);)
        if (!strncmp(f.path, "lib/", 4) && !lists(c->text, c->len, f.path))
            FAULT(c->pkg.name, ": ", f.path, " would go away, and programs may need it");
}

// Is `c` an app or a module in Lua: does it bring a file of it?
static bool in_lua(const coming_t *c) {
    pkg_file_t f;
    for (size_t at = 0; pkg_next_file(c->text, c->len, &at, &f);) {
        const size_t n = strlen(f.path);
        const char *slash = strrchr(f.path, '/');
        if (n > 4 && !strcmp(f.path + n - 4, ".lua") && strcmp(slash ? slash + 1 : f.path, "LICENCE.lua"))
            return true;
    }
    return false;
}

// What speaks against `c`, in pieces. False once all of it is said.
static bool judge_one(shell_t *sh, job_t *j, const coming_t *c) {
    const pkg_t *have = installed(j, c->pkg.name);
    if (j->judging) {
        if (j->other < j->coming_n + j->there_n) {
            judge_others(sh, j, c);
            if (j->other == j->coming_n + j->there_n && have)
                (void)load_text(sh, j, c->pkg.name);
            return true;
        }
        if (judge_files(sh, j, c))
            return true;
        judge_libraries(sh, j, c);
        drop_text(j);
        j->judging = false;
        return false;
    }
    j->judging = true;
    j->other = 0;
    drop_text(j);
    memset(j->seen, 0, sizeof(j->seen));
    int than = have ? pkg_version_cmp(&c->pkg.version, &have->version) : 1;
    if (than <= 0 && !j->force) {
        char v[PKG_VERSION_TEXT];
        strcpy(v, version(have));
        FAULT(c->pkg.name, ": ", v, " is installed", than ? ", which is newer" : "", " (-f installs ",
              version(&c->pkg), than ? "" : " again", ")");
    }
    if (!have && in_lua(c))             // a program can't know whether this one has it
        SAY(c->pkg.name, ": in Lua: it runs only on an SOS that has Lua");
    if (!have && !j->force) {
        fs_err_t err = is_there(j, pkgarea_path(&j->area, j->path, "apps/", c->pkg.name));
        if (err == FS_OK)
            FAULT(c->pkg.name, ": ", j->path, " is there and no package's (-f replaces it)");
        else if (err != FS_NOENT && err != FS_NOPATH)       // it may be there
            FAULT(c->pkg.name, ": ", j->path, ": ", fs_strerror(err));
    }
    return true;
}

// Whether every need is met afterwards, and the order.
static void plan(shell_t *sh, job_t *j) {
    pkg_item_t items[PKG_PLAN_MAX];
    size_t n = 0;
    for (unsigned i = 0; i < j->coming_n; i++)
        items[n++] = (pkg_item_t){&j->coming[i]->pkg, PKG_COMING};
    for (unsigned i = 0; i < j->there_n; i++) {
        const pkg_t *p = &j->there[i]->pkg;
        bool going = false, replaced = to_come(j, p->name);
        for (unsigned a = 0; j->what == DO_REMOVE && a < j->args; a++)
            going |= !strcmp(j->arg[a], p->name);
        if (replaced)
            continue;
        if (n == PKG_PLAN_MAX) {
            FAULT("too many packages");
            return;
        }
        items[n++] = (pkg_item_t){p, going ? PKG_GOING : PKG_THERE};
    }
    for (unsigned i = 0; i < j->libs_n && n < PKG_PLAN_MAX; i++)
        items[n++] = (pkg_item_t){&j->libs[i]->pkg, PKG_THERE};
    pkg_plan(items, n, j->order, &j->order_n, say_fault, &(saying_t){sh, j});
}

// Whether one of the packages to remove from arg[from] on needs arg[k].
static bool needed_still(const job_t *j, unsigned from, unsigned k) {
    for (unsigned i = from; i < j->args; i++) {
        const pkg_t *p = installed(j, j->arg[i]);
        if (i != k && p && needs_it(p, j->arg[k]))
            return true;
    }
    return false;
}

// Each once, and what needs another before it: a stop on the way leaves none without what it needs.
static void order_removal(job_t *j) {
    for (unsigned i = 0; i < j->args; i++)
        for (unsigned k = i + 1; k < j->args;) {
            if (strcmp(j->arg[i], j->arg[k]) != 0) {
                k++;
                continue;
            }
            heap_release(HEAP_FILES, j->arg[k]);
            j->arg[k] = j->arg[--j->args];
        }
    for (unsigned i = 0; i < j->args; i++)
        for (unsigned k = i; k < j->args; k++)
            if (!needed_still(j, i, k)) {
                char *first = j->arg[k];
                j->arg[k] = j->arg[i];
                j->arg[i] = first;
                break;
            }
}

static bool judge(shell_t *sh, job_t *j) {
    if (j->what == DO_REMOVE) {
        for (unsigned a = 0; a < j->args; a++)
            if (!installed(j, j->arg[a]))
                FAULT(j->arg[a], ": not installed");
            else if (!strcmp(j->arg[a], "base") && j->area.pages && !j->force)
                FAULT("base has pkg itself: without it nothing can be installed until a computer brings it back (-f removes it)");
    } else if (j->at < j->coming_n) {
        if (!judge_one(sh, j, j->coming[j->at]))
            j->at++;
        return true;
    }
    plan(sh, j);
    if (j->faults) {
        shell_eprintf(sh, "nothing %s\n", j->what == DO_REMOVE ? "removed" : "installed");
        return finish(j);
    }
    for (unsigned a = 0; j->what == DO_REMOVE && a < j->args; a++)
        if (pkg_name_library(j->arg[a]))
            SAY("programs in homes, and those that somebody compiled, don't start any more if they need ", j->arg[a]);
    if (j->what == DO_REMOVE)
        order_removal(j);
    j->at = 0;
    j->state = j->what == DO_REMOVE ? TAKE_OUT : UNPACK;
    return true;
}

// --- installing ----------------------------------------------------------------------------------

static coming_t *current(const job_t *j) {
    return j->coming[j->order[j->at]];
}

static bool not_unpacked(shell_t *sh, job_t *j, const char *what, const char *why) {
    close_archive(j);
    close_out(j);
    return give_up(sh, j, what, why);
}

// The directories above `rest`, and the file itself opened, in .new.
static fs_err_t open_new(job_t *j, const char *rest) {
    char in[PKG_PATH_MAX + 8];
    snprintf(in, sizeof(in), ".new/%s", rest);
    pkgarea_path(&j->area, j->path, "apps/", in);
    fs_err_t err = files_make_dirs(j->who, j->path, false);
    if (err == FS_OK)
        err = fs_open(&j->out, j->who, j->path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    j->out_open = err == FS_OK;
    return err;
}

static fs_err_t write_text(job_t *j, const char *name, const char *text, size_t len) {
    char rest[PKG_NAME_MAX + 16];
    size_t put;
    snprintf(rest, sizeof(rest), "apps/%s/%s", current(j)->pkg.name, name);
    fs_err_t err = open_new(j, rest);
    if (err == FS_OK)
        err = fs_write(&j->out, text, len, &put);
    if (err != FS_OK)
        return err;
    j->out_open = false;
    return fs_close_as(&j->out, j->who, NULL, FS_MODE_FILE);
}

// .new made, with PKG and its signature as they were checked.
static bool begin_unpack(shell_t *sh, job_t *j) {
    const coming_t *c = current(j);
    fs_err_t err = files_make_dirs(j->who, pkgarea_path(&j->area, j->path, "apps", ""), true);
    if (err == FS_OK)
        err = files_make_dirs(j->who, pkgarea_path(&j->area, j->path, "bin", ""), true);
    if (err == FS_OK && j->area.pages)
        err = files_make_dirs(j->who, pkgarea_path(&j->area, j->path, "man", ""), true);
    if (err == FS_OK && j->area.pages)
        err = files_make_dirs(j->who, pkgarea_path(&j->area, j->path, "lib", ""), true);
    if (err == FS_OK)
        err = fs_mkdir_flags(j->who, pkgarea_path(&j->area, j->path, "apps/", ".new"), FS_O_PRIVATE);
    if (err == FS_OK)
        err = write_text(j, "PKG", c->text, c->len);
    if (err == FS_OK && c->sig_len)
        err = write_text(j, "PKG.sig", c->sig, c->sig_len);
    if (err != FS_OK)
        return not_unpacked(sh, j, j->path, fs_strerror(err));
    memset(j->seen, 0, sizeof(j->seen));
    j->seen_n = 0;
    return open_archive(sh, j, c);
}

// The current file is whole: it must be what PKG says.
static const char *end_file(job_t *j) {
    uint8_t got[WC_SHA256_DIGEST_SIZE];
    if (!j->hashing)
        return NULL;
    int bad = wc_Sha256Final(&j->sha, got);
    wc_Sha256Free(&j->sha);
    j->hashing = false;
    if (bad || memcmp(got, j->file.sha256, sizeof(got)) != 0)
        return "not the file PKG lists: the archive is damaged or was changed";
    j->seen[j->file_n / 32] |= 1u << (j->file_n % 32);
    j->seen_n++;
    if (!j->out_open)
        return NULL;
    j->out_open = false;
    const fs_time_t date = fs_time_s(j->mtime);
    fs_err_t err = fs_close_as(&j->out, j->who, &date, j->file.path[0] == 'b' ? 0755u : FS_MODE_FILE);
    return err == FS_OK ? NULL : fs_strerror(err);
}

// The next entry: one that PKG lists, not had yet.
static const char *begin_file(job_t *j, const char **name) {
    const coming_t *c = current(j);
    const tar_entry_t *e = &j->arc->tar.entry;
    bool stripped;
    static char clean[PKG_PATH_MAX + 1];
    *name = e->name;
    if (e->refused)
        return e->refused;
    if (e->kind == TAR_DIR)
        return NULL;
    if (e->kind != TAR_FILE)
        return "not a file: a package has only files";
    const char *why = tar_name_clean(e->name, clean, sizeof(clean), &stripped);
    if (why)
        return why;
    size_t n = strlen(c->pkg.name);
    if (!strncmp(clean, "apps/", 5) && !strncmp(clean + 5, c->pkg.name, n)) {
        bool sig = !strcmp(clean + 5 + n, "/PKG.sig");
        if (sig && !c->sig_len)
            return "a signature has to be right behind PKG";
        if (sig || !strcmp(clean + 5 + n, "/PKG"))
            return NULL;                        // written already, as they were checked
    }
    size_t at = 0;
    for (j->file_n = 0;; j->file_n++) {
        if (!pkg_next_file(c->text, c->len, &at, &j->file))
            return "not in PKG's list";
        if (!strcmp(j->file.path, clean))
            break;
    }
    if (j->seen[j->file_n / 32] >> (j->file_n % 32) & 1)
        return "there twice";
    if (wc_InitSha256(&j->sha) != 0)
        return "out of memory";
    j->hashing = true;
    j->mtime = e->mtime;
    if (!pkgarea_takes(&j->area, clean))
        return NULL;                            // checked all the same
    fs_err_t err = open_new(j, clean);
    return err == FS_OK ? NULL : fs_strerror(err);
}

// Before the step after which a run has to be finished: whether a launcher, page or library that goes or is replaced is in
// use. Whoever may read one could hold up every later run with it else. A file opened after this is waited for, or left to
// the next run (pkgput_step()).
static bool ask_if_free(job_t *j, const char *name) {
    pkg_t *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*p));
    const char *why;
    bool may_pass;
    drop_text(j);
    if (p)                          // without it there is less to ask, no more
        j->out_text = pkgarea_pkg(&j->area, name, &j->out_len, p, &why, &may_pass);
    heap_release(HEAP_FILES, p);
    j->busy_since = 0;
    j->state = FREE;
    return true;
}

// The time for a file in use is over; said when it begins.
static bool waited(shell_t *sh, job_t *j, const char *path, uint32_t *wait) {
    uint64_t now = time_us_64();
    if (!j->busy_since) {
        j->busy_since = now ? now : 1;
        SAY(path, ": in use, waiting");
    }
    *wait = WAKE_CORE1;
    return now - j->busy_since > BUSY_US;
}

static bool ready(shell_t *sh, job_t *j);
static bool take_out(shell_t *sh, job_t *j);

// A file a call.
static bool ask_free(shell_t *sh, job_t *j, uint32_t *wait) {
    const coming_t *c = j->what == DO_REMOVE ? NULL : current(j);
    pkg_file_t f;
    size_t *at = &j->free_at;
    size_t before = *at;
    bool more = c && pkg_next_file(c->text, c->len, at, &f);
    if (!more) {
        at = &j->out_at;
        before = *at;
        more = j->out_text && pkg_next_file(j->out_text, j->out_len, at, &f);
    }
    if (!more) {
        drop_text(j);
        return c ? ready(sh, j) : take_out(sh, j);
    }
    if (!outside(j, &f))
        return true;
    fs_file_t file;
    fs_err_t err = fs_open(&file, j->who, pkgarea_path(&j->area, j->path, f.path, ""), FS_O_WRITE);
    if (err == FS_OK)
        (void)fs_close(&file);      // as it was
    if (err != FS_BUSY) {           // any other error is for the step that changes something
        j->busy_since = 0;
        return true;
    }
    *at = before;
    if (!waited(sh, j, j->path, wait))
        return true;
    j->busy_since = 0;
    drop_text(j);
    SAY(c ? c->pkg.name : j->arg[j->at], c ? ": not installed: a file that it replaces is in use" : ": not removed: a file of it is in use");
    return give_up(sh, j, j->path, fs_strerror(err));
}

static bool all_there(shell_t *sh, job_t *j) {
    const coming_t *c = current(j);
    pkg_file_t f;
    size_t at = 0;
    for (unsigned i = 0; pkg_next_file(c->text, c->len, &at, &f); i++)
        if (!(j->seen[i / 32] >> (i % 32) & 1))
            return not_unpacked(sh, j, f.path, "missing from the archive");
    close_archive(j);
    j->free_at = 0;
    return ask_if_free(j, c->pkg.name);
}

// All of it is unpacked, and nothing it replaces is in use: from here on it is finished, not undone.
static bool ready(shell_t *sh, job_t *j) {
    const coming_t *c = current(j);
    // On the card before .new gets the name that says so.
    fs_err_t err = fs_sync(&j->lock);           // the whole card's, whichever file it is asked for
    char from[PKGAREA_PATH];
    if (err == FS_OK)
        err = fs_rename(j->who, pkgarea_path(&j->area, from, "apps/", ".new"),
                        pkgarea_path(&j->area, j->path, "apps/", ".ready"), 0);
    if (err != FS_OK)
        return not_unpacked(sh, j, c->pkg.name, fs_strerror(err));
    pkgput_start(&j->put, &j->area, false);
    j->state = PLACE;
    return true;
}

static bool unpack(shell_t *sh, job_t *j, uint32_t *wait) {
    if (!j->arc_open)
        return begin_unpack(sh, j);
    const char *why = NULL, *name = j->file.path;
    j->arc->writing = j->out_open;
    switch (tarread_step(sh, j->arc)) {
    case TARREAD_ENTRY:
        why = end_file(j);
        if (!why)
            why = begin_file(j, &name);
        break;
    case TARREAD_DATA: {
        size_t put;
        if (j->hashing && wc_Sha256Update(&j->sha, j->arc->tar.data, (word32)j->arc->tar.data_len) != 0)
            why = "the hash failed";
        fs_err_t err = j->out_open && !why ? fs_write(&j->out, j->arc->tar.data, j->arc->tar.data_len, &put) : FS_OK;
        if (err != FS_OK)
            why = fs_strerror(err);
        break;
    }
    case TARREAD_END:
        why = end_file(j);
        if (!why)
            return all_there(sh, j);
        break;
    case TARREAD_FAILED:
        name = current(j)->path;
        why = j->arc->error;
        break;
    case TARREAD_DECODING:
        *wait = WAKE_CORE1;
        break;
    default:
        break;
    }
    if (!why)
        return true;
    snprintf(j->path, sizeof(j->path), "%.*s", (int)sizeof(j->path) - 1, name);  // may be the archive's, about to close
    return not_unpacked(sh, j, j->path, why);
}

// Is that file of the package a native program that may run command lines (SOS_NOTE_RUNS_LINES)? No as well when it can't be said:
// the program's start reads the mark again.
static __attribute__((noinline)) bool may_run_lines(job_t *j, const char *file) {
    struct { uint8_t head[LOAD_HEAD], more[LOAD_MORE]; } *b = heap_zalloc_in(HEAP_FILES, HEAP_BULK, sizeof(*b));
    if (!b)
        return false;
    bool may = false;
    if (fs_open(&j->out, j->who, pkgarea_path(&j->area, j->path, file, ""), FS_O_READ) == FS_OK) {
        size_t n;
        uint32_t len;
        const char *why;
        uint32_t at = fs_read(&j->out, b->head, sizeof(b->head), &n) == FS_OK ? load_more_at(b->head, fs_size(&j->out), &len, &why) : 0;
        may = at && len <= sizeof(b->more) && fs_seek(&j->out, at) == FS_OK && fs_read(&j->out, b->more, len, &n) == FS_OK && n == len &&
              load_runs_lines(b->more);
        (void)fs_close(&j->out);
    }
    heap_release(HEAP_FILES, b);
    return may;
}

// What was added that runs by name, and as what. A program a call.
static __attribute__((noinline)) bool show_programs(shell_t *sh, job_t *j) {
    const coming_t *c = current(j);
    pkg_file_t f;
    do {
        if (!pkg_next_file(c->text, c->len, &j->out_at, &f)) {
            if (++j->at == j->order_n)
                return finish(j);
            j->state = UNPACK;
            return true;
        }
    } while (strncmp(f.path, "bin/", 4) != 0);
    char head[BYNAME_READ_MAX], shown[BYNAME_SHOW_MAX + 1];
    size_t n = 0;
    fs_err_t err = fs_open(&j->out, j->who, pkgarea_path(&j->area, j->path, f.path, ""), FS_O_READ);
    if (err == FS_OK) {
        err = fs_read(&j->out, head, sizeof(head), &n);
        (void)fs_close(&j->out);
    }
    byname_kind_t kind = err == FS_OK ? byname_first_line(head, n, NULL, shown, sizeof(shown)) : BYNAME_REFUSED;
    pkg_say(sh, 1, "  ", f.path + 4, " (", kind == BYNAME_REFUSED ? "can't run" : byname_runner(kind), ")", NULL);
    if (kind != BYNAME_REFUSED && may_run_lines(j, f.path))
        SAY("  ", f.path + 4, " can run command lines with the rights of whoever starts it");
    return true;
}

static bool put_failed(shell_t *sh, job_t *j, const char *name) {
    SAY(j->put.at, ": ", fs_strerror(j->put.err));
    if (j->put.undone)
        SAY(name, ": not installed; the version before is as it was");
    else
        SAY(NOT_FINISHED);
    shell_job_failed(sh);
    return j->put.undone ? finish(j) : job_end(j);
}

// A piece of it. A library that is being read, as a program starts, is tried again for a while.
static pkgput_result_t put_step(shell_t *sh, job_t *j, uint32_t *wait) {
    pkgput_result_t r = pkgput_step(&j->put);
    if (r != PKGPUT_BUSY) {
        j->busy_since = 0;
        return r;
    }
    if (!waited(sh, j, j->put.at, wait))
        return PKGPUT_MORE;
    j->busy_since = 0;
    return pkgput_give_up(&j->put);
}

static bool place(shell_t *sh, job_t *j, uint32_t *wait) {
    const coming_t *c = current(j);
    switch (put_step(sh, j, wait)) {
    case PKGPUT_MORE:
        return true;
    case PKGPUT_FAILED:
        return put_failed(sh, j, c->pkg.name);
    default:
        break;
    }
    SAY("installed ", c->pkg.name, " ", version(&c->pkg), " in ", j->area.top, "/apps");
    if (!j->area.pages && strstr(c->text, " man/"))
        SAY("its manual pages are left out: only the system has pages");
    if (j->area.pages)
        shell_log_change(sh, "installed %s %s (%s)", c->pkg.name, version(&c->pkg),
                         c->verdict.is == PKGSIG_GOOD ? c->verdict.by : "not signed by a trusted key");
    j->changed++;
    j->out_at = 0;
    j->state = PROGRAMS;
    return true;
}

// --- removing ------------------------------------------------------------------------------------

// The directory goes first, by one rename: a package in use stays whole, and from then on the removal is finished,
// by this run or the next. pkgput takes its launchers and pages out by the PKG in .old, then .old.
static bool begin_taking_out(job_t *j) {
    return j->at == j->args ? finish(j) : ask_if_free(j, j->arg[j->at]);
}

static bool take_out(shell_t *sh, job_t *j) {
    char from[PKGAREA_PATH];
    fs_err_t err = fs_rename(j->who, pkgarea_path(&j->area, from, "apps/", j->arg[j->at]),
                             pkgarea_path(&j->area, j->path, "apps/", ".old"), 0);
    if (err != FS_OK)
        return give_up(sh, j, from, fs_strerror(err));
    pkgput_start(&j->put, &j->area, false);
    j->taking = true;
    j->state = RECOVER;
    return true;
}

static bool taken_out(shell_t *sh, job_t *j) {
    const char *name = j->arg[j->at++];
    SAY("removed ", name);
    if (j->area.pages)
        shell_log_change(sh, "removed %s", name);
    j->taking = false;
    j->state = TAKE_OUT;
    return true;
}

// --- the job -------------------------------------------------------------------------------------

static bool recover(shell_t *sh, job_t *j, uint32_t *wait) {
    switch (put_step(sh, j, wait)) {
    case PKGPUT_MORE:
        return true;
    case PKGPUT_FAILED:
        if (j->put.undone) {                    // thrown away: nothing is left begun
            SAY(j->put.at, ": ", fs_strerror(j->put.err));
            SAY(j->put.name, ": an update that was cut short is thrown away; the version before is as it was");
            pkgput_start(&j->put, &j->area, true);
            return true;
        }
        if (j->taking)
            return put_failed(sh, j, j->arg[j->at]);
        SAY("finishing an earlier run: ", j->put.at, ": ", fs_strerror(j->put.err));
        SAY("try again; if that keeps failing, it has to be moved or removed by hand first");
        shell_job_failed(sh);
        return job_end(j);
    default:
        break;
    }
    if (j->taking)
        return taken_out(sh, j);
    if (j->put.found || j->put.removing) {
        const char *name = j->put.name[0] ? j->put.name : "a package";
        const char *what = j->put.found ? "installing" : "removing";
        SAY("finished ", what, " ", name, ", which was cut short");
        if (j->area.pages)
            shell_log_change(sh, "finished %s %s, which was cut short", what, name);
    }
    if (j->state == CLEAN)
        return job_end(j);
    return start_scan(sh, j);
}

// One block of the index.
static bool offers(shell_t *sh, job_t *j) {
    if (need_index(j))
        return true;
    pkg_offer_t *o = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*o));
    if (!o)
        return give_up(sh, j, "out of memory", NULL);
    const char *why;
    unsigned line = 0;
    bool more = pkg_next_offer(j->index, j->index_len, &j->out_at, &line, o, &why);
    if (more && (!j->args || strstr(o->pkg.name, j->arg[0]) || strstr(o->pkg.about, j->arg[0]))) {
        show_line(sh, &o->pkg, kb(o->size));
        j->changed++;
    }
    heap_release(HEAP_FILES, o);
    if (more)
        return true;
    if (!j->changed)
        shell_eprintf(sh, "the repository has none%s\n", j->args ? " like that" : "");
    return job_end(j);
}

static bool advance(shell_t *sh, job_t *j, uint32_t *wait) {
    switch (j->state) {
    case RECOVER:
    case CLEAN:
        return recover(sh, j, wait);
    case SCAN:
        return scan(sh, j);
    case CHOOSE:
        return choose(sh, j);
    case INDEX:
        return index_step(sh, j, wait);
    case CHECK:
        return check(sh, j);
    case GET:
        return get_step(sh, j, wait);
    case READ_ARCHIVE:
        return read_archive(sh, j, wait);
    case NEEDS:
        return needs(sh, j);
    case BESIDE:
        return beside(sh, j);
    case JUDGE:
        return judge(sh, j);
    case UNPACK:
        return unpack(sh, j, wait);
    case PLACE:
        return place(sh, j, wait);
    case PROGRAMS:
        return show_programs(sh, j);
    case TAKE_OUT:
        return begin_taking_out(j);
    case FREE:
        return ask_free(sh, j, wait);
    case OFFERS:
        return offers(sh, j);
    }
    return job_end(j);
}

static bool pkg_step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (cancel || files_card_changed(j->hold)) {
        SAY("stopped: ", cancel ? shell_stop_reason(sh) : FILES_CARD_CHANGED);
        if (j->state == PLACE && j->put.undone)
            SAY(j->put.name, ": not installed; the version before is as it was");
        else if (j->state == PLACE || j->taking)
            SAY(NOT_FINISHED);
        shell_job_failed(sh);
        return job_end(j);
    }
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        uint32_t wait = 0;                      // WAKE_*: what the step has to wait for
        if (!shell_job_room(sh, LINE_ROOM))
            return true;
        if (!advance(sh, j, &wait))
            return false;
        if (wait) {
            shell_job_wait_event(sh, wait, time_us_64() + WAIT_US);
            return true;
        }
    }
    shell_job_ready(sh);
    return true;
}

// --- the command ---------------------------------------------------------------------------------

static void usage(shell_t *sh) {
    shell_job_misused(sh);
    shell_eprintf(sh, "usage: pkg install [-f] <name>...\n"
                      "       pkg install [-f] [--unsigned] <archive>...\n"
                      "       pkg update [<name>...]\n");
    shell_eprintf(sh, "       pkg available [<text>]\n"
                      "       pkg remove [-f] <name>...\n"
                      "       pkg list\n"
                      "       pkg info <name>|<archive>\n");
    shell_eprintf(sh, "       pkg key [add <file> | remove <name> | new <file> [<name>]]\n"
                      "       pkg pack|build [-f] [-s <key>] [<directory>]\n");
}

static void fail(shell_t *sh, const char *why) {
    SAY(why);
    shell_job_failed(sh);
}

// This shell's area: the system's for root, else the user's home.
static bool own_area(shell_t *sh, job_t *j) {
    char home[PKGAREA_PATH];
    if (shell_is_root(sh)) {
        pkgarea_system(&j->area, j->who);
        return true;
    }
    files_home_dir(j->who->uid, shell_user(sh), home, sizeof(home));
    if (!strcmp(home, "/") || !pkgarea_home(&j->area, j->who, home)) {
        if (!changes(j)) {                      // there is the system's to look at
            pkgarea_system(&j->area, j->who);
            return true;
        }
        fail(sh, "you have no home directory to install in; the system's packages are root's");
        return false;
    }
    return true;
}

static bool parse(shell_t *sh, job_t *j, int argc, char **argv) {
    static const char *const words[] = {"install", "update", "remove", "list", "info", "available"};
    static const uint8_t least[] = {1, 0, 1, 0, 1, 0}, most[] = {ARGS_MAX, ARGS_MAX, ARGS_MAX, 0, 1, 1};
    unsigned w = 0;
    while (w < sizeof(words) / sizeof(words[0]) && (argc < 2 || strcmp(argv[1], words[w]) != 0))
        w++;
    if (w == sizeof(words) / sizeof(words[0])) {
        usage(sh);
        return false;
    }
    j->what = (what_t)w;
    for (int i = 2; i < argc; i++) {
        bool option = argv[i][0] == '-' && j->what == DO_INSTALL;
        if ((option || j->what == DO_REMOVE) && !strcmp(argv[i], "-f")) {
            j->force = true;
        } else if (option && !strcmp(argv[i], "--unsigned")) {
            j->take_unsigned = true;
        } else if (argv[i][0] == '-' || !argv[i][0]) {
            usage(sh);
            return false;
        } else if (j->args == most[w]) {
            if (most[w] < ARGS_MAX)
                usage(sh);
            else
                fail(sh, "too many packages at once");
            return false;
        } else if (!(j->arg[j->args] = heap_strdup(HEAP_FILES, argv[i]))) {
            fail(sh, "out of memory");
            return false;
        } else {
            j->args++;
        }
    }
    if (j->args < least[w]) {
        usage(sh);
        return false;
    }
    bool archives = j->what == DO_INSTALL || j->what == DO_INFO;
    for (unsigned i = 0; i < j->args; i++) {
        bool archive = archives && is_archive(j->arg[i]);
        if (j->what == DO_AVAILABLE)
            continue;
        if (!archive && !pkg_name_ok(j->arg[i])) {
            SAY(j->arg[i], ": not a package's name", archives ? ", nor an archive's (.tgz, or with a '/')" : "");
            shell_job_failed(sh);
            return false;
        }
        if (!archive && j->take_unsigned) {
            fail(sh, "--unsigned is for archives on the card, never for downloads");
            return false;
        }
    }
    return true;
}

// What reads or writes archives, or the index, leaves room: for the archive's reader and gzip only if it opens archives. The reader is taken here, for the whole run,
// so that none ends half-way for want of it.
static bool take_reader(shell_t *sh, job_t *j) {
    if (j->what == DO_LIST || (j->what == DO_INFO && !is_archive(j->arg[0])))
        return true;
    bool archives = j->what == DO_INSTALL || j->what == DO_UPDATE || j->what == DO_INFO;
    size_t need = archives ? heap_bulk_sram(sizeof(*j->arc)) + unz_heap_sram() : 0;
    if (!heap_admits(need + TARREAD_KEEP)) {
        shell_eprintf(sh, "pkg: not enough memory: needs %u KB more and keeps %u KB free; %u KB free\n",
                      (unsigned)(need / 1024), TARREAD_KEEP / 1024, (unsigned)(heap_free() / 1024));
        shell_job_failed(sh);
        return false;
    }
    // Holds file handles and their buffers, as the job does
    if (archives && !(j->arc = heap_zalloc_in(HEAP_FILES, FS_HEAP_FILES, sizeof(*j->arc)))) {
        fail(sh, "out of memory");
        return false;
    }
    return true;
}

static bool begin(shell_t *sh, job_t *j) {
    j->hold = files_hold();
    fs_err_t err = pkgkeys_load(j->who, &j->keys);
    if (err != FS_OK) {
        SAY(CARD_PKG_KEYS, ": ", fs_strerror(err));
        shell_job_failed(sh);
        return false;
    }
    if (j->what == DO_AVAILABLE) {
        j->state = OFFERS;
        return true;
    }
    if (changes(j)) {
        err = pkgarea_lock(&j->area, &j->lock, j->what == DO_INSTALL);
        j->locked = err == FS_OK;
        if (err != FS_OK && err != FS_NOENT && err != FS_NOPATH) {     // those two: nothing is installed, and the scan says it
            SAY(j->area.top, "/apps: ", err == FS_BUSY ? PKGAREA_BUSY : fs_strerror(err));
            shell_job_failed(sh);
            return false;
        }
        pkgput_start(&j->put, &j->area, true);
        j->state = RECOVER;
        return true;
    }
    j->arg_at = j->what == DO_INFO && is_archive(j->arg[0]);
    j->state = SCAN;
    err = fs_opendir(&j->dir, j->who, pkgarea_path(&j->area, j->path, "apps", ""));
    j->dir_open = err == FS_OK;
    if (err == FS_OK || err == FS_NOENT || err == FS_NOPATH)
        return true;
    SAY(j->path, ": ", fs_strerror(err));
    shell_job_failed(sh);
    return false;
}

static void run_pkg(shell_t *sh, int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "key")) {
        if (!pkgkeys_command(sh, argc - 1, argv + 1) && !pkgsign_command(sh, argc - 1, argv + 1))
            usage(sh);
        return;
    }
    if (argc > 1 && (!strcmp(argv[1], "pack") || !strcmp(argv[1], "build"))) {
        if (!pkgpack_command(sh, argc - 1, argv + 1))
            usage(sh);
        return;
    }
    if (argc < 2) {
        usage(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    if (!heap_admits(heap_bulk_sram(sizeof(job_t)) + TARREAD_KEEP)) {
        fail(sh, "not enough memory");
        return;
    }
    // Holds file handles and their buffers: FS_HEAP_FILES (fs/fs.h)
    job_t *j = heap_zalloc_in(HEAP_FILES, FS_HEAP_FILES, sizeof(*j));
    if (!j) {
        fail(sh, "out of memory");
        return;
    }
    j->who = files_cred(sh);
    if (parse(sh, j, argc, argv) && own_area(sh, j) && take_reader(sh, j) && begin(sh, j))
        shell_run_job(sh, pkg_step, j);
    else
        job_end(j);
}

const shell_cmd_t pkg_commands[] = {
    {"pkg", NULL, run_pkg, NULL, 0},
    {0},
};
