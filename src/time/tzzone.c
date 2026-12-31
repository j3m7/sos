// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "time/tzzone.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#if SOS_HAVE_FILES                  // the zones are read from the card's bundle; with no card,
                                    // only a zone saved before and `timectl zone utc`
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/repo_url.h"
#include "core/version.h"
#include "files/files.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/stage.h"
#include "files/sdcard.h"
#include "files/gz.h"
#include "fs/fs.h"
#include "net/http.h"
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "sos_bundle_hashes.h"      // generated: cmake/bundle_hashes.cmake
#endif
#include "time/timeconv.h"
#include "time/timesync.h"
#include "time/tzbundle.h"
#include "time/tzrule.h"

#if SOS_HAVE_FILES
#define TZZONE_PATH     "tz/zones.bundle.gz"        // in the repository, at the firmware's
                                                    // commit (core/repo_url.h, #498): the bundle
                                                    // gzipped (#994), inflated onto the card
#define TZZONE_SIZE_MAX (64 * 1024)                 // the bundle is about 17 KB
#define TZZONE_SIZE_TEXT "64 KB"                    // TZZONE_SIZE_MAX, in messages
#define TZZONE_GZ_MAX   (16 * 1024)                 // gzipped, it is about 5 KB
#define TZZONE_STEP_US  20000                       // most of a main-loop pass a job takes
#define TZZONE_LIST_LINE (TZBUNDLE_LINE_MAX + 8)    // a listing line: "  name  rule\r\n"

// How to install the bundle from a file, when there's none to download or none on the card: root
// puts it in /var/conf, where no other user can change it (tools/tz-install.sh root@<host> does,
// over SFTP, and runs the install), and `--from` takes it from there (users.md §8.1). Not one
// call: shell_eprintf() formats at most 255 bytes.
static void from_hint(shell_t *sh) {
    shell_eprintf(sh, "from this machine, as root: tools/tz-install.sh root@<host> puts the "
                      "bundle in " CARD_CONF " and installs it\n");
    shell_eprintf(sh, "or put it in " CARD_CONF "/zones.bundle yourself (root over SFTP) and, as "
                      "root: timectl zone install --from " CARD_CONF "/zones.bundle\n");
}

// A line of the file handle ctx (an fs_file_t), as f_gets() gave it (fs_gets(): the same pieces
// of a long line): false when nothing was read, at the end or after an error, which f_gets()
// didn't tell apart either.
static bool read_fil(void *ctx, char *buf, size_t cap) {
    size_t len;
    (void)fs_gets(ctx, buf, cap, &len);
    return len != 0;
}

// A file bigger than any bundle install takes isn't one: it is never read, so a few MB put on the
// card can't hold core 0 past the watchdog in one synchronous pass (#896). Every read bounded by
// it reads at most TZZONE_SIZE_MAX bytes, a line with no newline included.
static bool too_big(const fs_file_t *f) {
    return fs_size(f) > TZZONE_SIZE_MAX;
}

// The card's bundle is read as FS_SYSTEM wherever it is read (the zone shown or set, the listing,
// Tab): its path is the firmware's own, TZZONE_BUNDLE, never one a person names, so the read is
// SOS's, whichever shell asked for it (as the install writes it as FS_SYSTEM, the fixed source).

// Look name up in the bundle at path (the card mounted). FS_OK unless the file can't be opened;
// one too big for a bundle is TZBUNDLE_NOT_A_BUNDLE.
static fs_err_t look_up(const char *path, const char *name, tzbundle_result_t *res,
                        tzbundle_find_t *out) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_SYSTEM, path, FS_O_READ);
    if (err != FS_OK)
        return err;
    if (too_big(&f)) {
        memset(out, 0, sizeof(*out));       // nothing read: no zones, no lines
        *res = TZBUNDLE_NOT_A_BUNDLE;
    } else {
        *res = tzbundle_find(read_fil, &f, name, out);
    }
    fs_close(&f);
    return FS_OK;
}

#endif

static int64_t now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec;
}

void tzzone_print_local(shell_t *sh, int64_t t) {
    const sos_config_t *c = settings();
    if (!c->tz_name[0])
        return;
    tzrule_t r;
    const char *why = "";
    if (!tzrule_parse(c->tz_rule, &r, &why)) {
        shell_printf(sh, "local:  the saved rule for %s isn't usable (%s): 'timectl zone %s' again\n",
                     c->tz_name, why, c->tz_name);
        return;
    }
    tzrule_local_t l = tzrule_at(&r, t);
    char when[24], off[10];
    timeconv_format(t + l.offset, when, sizeof(when));
    tzrule_format_offset(l.offset, off, sizeof(off));
    shell_printf(sh, "local:  %s %s (UTC%s, %s)\n", when, l.abbr, off, c->tz_name);
}

typedef struct { const char *name, *rule; } zone_t;

static const char *zone_change(sos_config_t *cfg, void *arg) {
    const zone_t *z = arg;
    snprintf(cfg->tz_name, sizeof(cfg->tz_name), "%s", z->name);
    snprintf(cfg->tz_rule, sizeof(cfg->tz_rule), "%s", z->rule);
    return NULL;
}

static void print_local_now(shell_t *sh) {
    if (timesync_clock_set())
        tzzone_print_local(sh, now_s());
    else
        shell_printf(sh, "local:  the clock isn't set ('timectl sync' sets it)\n");
}

// --- showing and setting ------------------------------------------------------------------------

static void show(shell_t *sh) {
    const sos_config_t *c = settings();
    if (c->tz_name[0]) {
        shell_printf(sh, "zone:   %s\nrule:   %s\n", c->tz_name, c->tz_rule);
        print_local_now(sh);
    } else {
#if SOS_HAVE_FILES
        shell_printf(sh, "zone:   UTC (none set; 'timectl zone list' lists them, "
                         "'timectl zone <name>' sets one)\n");
#else
        shell_printf(sh, "zone:   UTC (none set; no card on this board to read zones from)\n");
#endif
    }
#if SOS_HAVE_FILES
    tzbundle_find_t f;
    tzbundle_result_t res = TZBUNDLE_NOT_A_BUNDLE;
    if (!sdcard_mount(NULL)) {
        shell_printf(sh, "bundle: no card to read it from\n");
        return;
    }
    if (look_up(TZZONE_BUNDLE, c->tz_name[0] ? c->tz_name : "UTC", &res, &f) != FS_OK) {
        shell_printf(sh, "bundle: none on the card ('timectl zone install' downloads it)\n");
        return;
    }
    if (res == TZBUNDLE_NOT_A_BUNDLE) {
        shell_printf(sh, "bundle: " TZZONE_BUNDLE " isn't one ('timectl zone install' replaces it)\n");
        return;
    }
    shell_printf(sh, "bundle: tzdata %s on the card\n", f.version);
    if (!c->tz_name[0])
        return;
    if (res == TZBUNDLE_NOT_FOUND)
        shell_printf(sh, "        it has no zone %s; the saved rule stays in use\n", c->tz_name);
    else if (strcmp(f.rule, c->tz_rule))
        shell_printf(sh, "        its rule for %s is %s: the saved one may be stale, and "
                         "'timectl zone %s' takes the card's\n", c->tz_name, f.rule, c->tz_name);
#endif
}

#if SOS_HAVE_FILES
static void set(shell_t *sh, const char *name) {
    if (!shell_require_root(sh))
        return;
    if (!sdcard_mount(sh)) {
        shell_eprintf(sh, "not changed: the zones are read from the card\n");
        shell_job_failed(sh);
        return;
    }
    tzbundle_find_t f;
    tzbundle_result_t res = TZBUNDLE_NOT_A_BUNDLE;
    if (look_up(TZZONE_BUNDLE, name, &res, &f) != FS_OK) {
        shell_eprintf(sh, "not changed: no zone bundle on the card ('timectl zone install' downloads "
                          "it), or:\n");
        from_hint(sh);
        shell_job_failed(sh);
        return;
    }
    if (res == TZBUNDLE_NOT_A_BUNDLE) {
        shell_eprintf(sh, "not changed: " TZZONE_BUNDLE " isn't a zone bundle "
                          "('timectl zone install' replaces it)\n");
        shell_job_failed(sh);
        return;
    }
    if (res == TZBUNDLE_NOT_FOUND) {
        shell_eprintf(sh, "not changed: no zone %s in the card's bundle (tzdata %s)\n", name,
                      f.version);
        shell_job_failed(sh);
        if (f.near_count) {
            shell_eprintf(sh, "did you mean");
            for (unsigned i = 0; i < f.near_count; i++)
                shell_eprintf(sh, "%s %s", i ? "," : "", f.near[i]);
            shell_eprintf(sh, "?\n");
        } else {
            shell_eprintf(sh, "'timectl zone list [<prefix>]' lists them\n");
        }
        return;
    }
    zone_t z = {f.name, f.rule};
    if (shell_change_failed(sh, settings_change(zone_change, &z)))
        return;
    const sos_config_t *c = settings();
    shell_log_change(sh, "config: time zone %s (%s, tzdata %s)", c->tz_name,
                     c->tz_rule, f.version);
    shell_printf(sh, "zone:   %s\nrule:   %s (tzdata %s)\n", c->tz_name, c->tz_rule, f.version);
    print_local_now(sh);
}
#endif

static void clear(shell_t *sh) {
    if (!shell_require_root(sh))
        return;
    zone_t z = {"", ""};
    if (shell_change_failed(sh, settings_change(zone_change, &z)))
        return;
    shell_log_change(sh, "config: time zone UTC");
    shell_printf(sh, "zone:   UTC\n");
}

#if SOS_HAVE_FILES
// --- the listing --------------------------------------------------------------------------------

typedef struct {
    fs_file_t f;
    tzbundle_lines_t lines;
    char prefix[TZBUNDLE_NAME_MAX + 1];
    char line[TZBUNDLE_READ_MAX];
    unsigned shown;
    files_hold_t hold;              // the files hold (files.h), given back at the end
} list_job_t;

static bool list_end(list_job_t *j) {
    fs_close(&j->f);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    if (cancel)
        return list_end(j);
    for (int i = 0; i < 16; i++) {
        if (!shell_job_room(sh, TZZONE_LIST_LINE))
            return true;                    // wait for the client to read
        bool too_long;
        if (!tzbundle_next_line(&j->lines, j->line, &too_long)) {
            if (!j->shown) {
                shell_eprintf(sh, "no zone starts with %s\n", j->prefix);
                shell_job_failed_whole(sh);
            }
            return list_end(j);
        }
        char *name, *rule;
        if (!too_long && tzbundle_split(j->line, &name, &rule) &&
            tzbundle_has_prefix(name, j->prefix)) {
            shell_printf(sh, "  %-32s %s\n", name, rule);
            j->shown++;
        }
    }
    return true;
}

static void list(shell_t *sh, const char *prefix) {
    if (strlen(prefix) > TZBUNDLE_NAME_MAX) {
        shell_eprintf(sh, "no zone starts with that\n");
        shell_job_failed_whole(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    // Small (464 B): stays in SRAM, not worth the pool (psram.md §5)
    list_job_t *j = heap_zalloc_in(HEAP_FILES, HEAP_FAST, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "timectl zone: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    strcpy(j->prefix, prefix);
    fs_err_t err = fs_open(&j->f, &FS_SYSTEM, TZZONE_BUNDLE, FS_O_READ);
    char version[TZBUNDLE_VERSION_MAX + 1];
    bool too_long = false;
    j->lines = (tzbundle_lines_t){.read = read_fil, .ctx = &j->f};
    if (err != FS_OK) {
        shell_eprintf(sh, "no zone bundle on the card ('timectl zone install' downloads it)\n");
        shell_job_failed(sh);
    } else if (too_big(&j->f) || !tzbundle_next_line(&j->lines, j->line, &too_long) || too_long ||
               !tzbundle_version(j->line, version)) {
        shell_eprintf(sh, TZZONE_BUNDLE " isn't a zone bundle ('timectl zone install' replaces it)\n");
        shell_job_failed(sh);
        fs_close(&j->f);
    } else {
        shell_printf(sh, "zones in tzdata %s ('timectl zone <name>' sets one):\n", version);
        j->hold = files_hold();
        shell_run_job(sh, list_step, j);
        return;
    }
    heap_release(HEAP_FILES, j);
}

// --- installing ---------------------------------------------------------------------------------

// A complete bundle is staged (a download, or a copy of a file given with --from; files/stage.h):
// check it is a bundle, every line of it a zone, put it in place, and say what it means for the
// zone set. In job phases (#1033), so no main-loop pass reads more than about TZZONE_STEP_US of
// it, whatever its size up to TZZONE_SIZE_MAX:
//   SCAN    the staged copy read line by line (TZZONE_SCAN_LINES between looks at the clock),
//           counting zones and other lines, and noting the saved zone's line;
//           It must end at the file's end with no read error (a line read can't tell an early
//           stop from the end: read_staged() keeps the error): then every byte of the staged
//           copy has been checked;
//   COMMIT  stage_commit(), an atomic rename of that very file: the whole-file read above is
//           what stands in for reading the bundle back, so nothing reads it a second time;
//   REPORT  the version and zone count, and the saved zone's rule in the new bundle.
// Each phase ends its pass: the last of the scan, the commit (a dozen file operations) and the
// report each have one. A single line longer than the read buffer is read to its end by fs_gets()
// in one pass (at most TZZONE_SIZE_MAX bytes: far under the watchdog), as before.
// A failure, or Ctrl-C before COMMIT, removes the staged copy: the card's bundle is as it was,
// as it is after a power cut at any point. From COMMIT on the new bundle is in place.
// place_t lives here while the zone install is its only user; the man install's check, stage and
// commit (#1024) would be the second, the point to move it to files/.
#define TZZONE_SCAN_LINES 16

typedef enum { PLACE_SCAN, PLACE_COMMIT, PLACE_REPORT } place_phase_t;
typedef enum { PLACE_MORE, PLACE_DONE, PLACE_FAILED } place_result_t;

typedef struct {
    stage_t *st;                            // the job's stage, closed: complete, not committed
    fs_file_t f;                            // the staged copy, open while scanning
    fs_err_t read_err;                      // the first error reading it
    bool f_open;
    bool active;                            // begun, and not yet done, failed or cancelled
    place_phase_t phase;
    uint64_t size;                          // the staged copy's
    tzbundle_scan_t scan;
    tzbundle_find_t found;
    char saved[CONFIG_TZ_NAME_MAX + 1];     // the saved zone when the install began ("": none)
} place_t;

// Leave the place: the staged copy closed, and removed unless committed. Once only.
static void place_stop(place_t *p, bool committed) {
    if (p->f_open)
        fs_close(&p->f);
    p->f_open = false;
    if (p->active && !committed)
        stage_abort(p->st);
    p->active = false;
}

// The scan's reader: a line of the staged copy (ctx: the place) as read_fil() gives it, with the
// first read error kept for the check that the scan read the whole file.
static bool read_staged(void *ctx, char *buf, size_t cap) {
    place_t *p = ctx;
    size_t len;
    fs_err_t err = fs_gets(&p->f, buf, cap, &len);
    if (p->read_err == FS_OK)
        p->read_err = err;
    return len != 0;
}

static place_result_t place_failed(shell_t *sh, place_t *p) {
    shell_job_failed(sh);
    place_stop(p, false);
    return PLACE_FAILED;
}

// Start the check of the bundle complete in `st` (open). `saved`: the saved zone when the install
// began. False (said, and the staged copy removed) if it can't be read or isn't a bundle at all.
static bool place_begin(shell_t *sh, place_t *p, stage_t *st, const char *saved) {
    memset(p, 0, sizeof(*p));
    p->st = st;
    p->active = true;
    snprintf(p->saved, sizeof(p->saved), "%s", saved);
    char staged[STAGE_PATH_MAX];
    fs_err_t err = stage_close(st);
    stage_new_path(st, staged, sizeof(staged));
    // The staged copy is read as the stage wrote it: as its cred (FS_SYSTEM, the fixed source).
    if (err == FS_OK && (err = fs_open(&p->f, &st->who, staged, FS_O_READ)) == FS_OK)
        p->f_open = true;
    if (err != FS_OK) {
        shell_eprintf(sh, "timectl zone install: %s: %s\n", staged, fs_strerror(err));
        place_failed(sh, p);
        return false;
    }
    p->size = fs_size(&p->f);
    if (too_big(&p->f) || !tzbundle_scan_begin(&p->scan, read_staged, p, p->saved, &p->found)) {
        shell_eprintf(sh, "timectl zone install: what came isn't a zone bundle (0 zones, 0 other "
                          "lines); the card's is unchanged\n");
        place_failed(sh, p);
        return false;
    }
    return true;
}

// What the new bundle means for the saved zone (the last of REPORT).
static void place_report_zone(shell_t *sh, const place_t *p) {
    const sos_config_t *c = settings();
    if (!p->saved[0] && !c->tz_name[0]) {
        shell_eprintf(sh, "'timectl zone list' lists them, 'timectl zone <name>' sets one\n");
    } else if (strcmp(p->saved, c->tz_name)) {          // set (or cleared) during the install
        shell_eprintf(sh, "the zone was changed during the install; 'timectl zone' shows it\n");
    } else if (tzbundle_scan_result(&p->scan) == TZBUNDLE_NOT_FOUND) {
        shell_eprintf(sh, "it has no zone %s; the saved rule stays in use\n", c->tz_name);
    } else if (!strcmp(p->found.rule, c->tz_rule)) {
        shell_eprintf(sh, "the rule for %s is unchanged\n", c->tz_name);
    } else {
        shell_eprintf(sh, "the rule for %s is now %s (saved: %s); 'timectl zone %s' as root "
                          "takes it\n", c->tz_name, p->found.rule, c->tz_rule, c->tz_name);
    }
}

// One step of the place: PLACE_MORE until it is done (PLACE_DONE) or has failed (said).
static place_result_t place_step(shell_t *sh, place_t *p) {
    uint64_t t0 = time_us_64();
    if (p->phase == PLACE_SCAN) {
      for (;;) {
        if (tzbundle_scan_lines(&p->scan, TZZONE_SCAN_LINES, false)) {
            if (!loop_step_more(t0, time_us_64(), TZZONE_STEP_US, 1))
                return PLACE_MORE;
            continue;
        }
        bool whole = p->read_err == FS_OK && fs_tell(&p->f) == p->size;
        fs_close(&p->f);
        p->f_open = false;
        if (!whole) {                       // a read error ended the scan, not the file's end
            shell_eprintf(sh, "timectl zone install: reading the staged bundle: %s; the card's is "
                              "unchanged\n", fs_strerror(FS_IO));
            return place_failed(sh, p);
        }
        if (p->found.skipped || !p->found.zones) {
            shell_eprintf(sh, "timectl zone install: what came isn't a zone bundle (%u zones, %u "
                              "other lines); the card's is unchanged\n", p->found.zones,
                          p->found.skipped);
            return place_failed(sh, p);
        }
        p->phase = PLACE_COMMIT;
        return PLACE_MORE;                  // the commit next pass
      }
    }
    if (p->phase == PLACE_COMMIT) {
        // From the fixed source, as man install (fs-layout.md §3.1): the system writing.
        fs_err_t err = files_make_dirs(&FS_SYSTEM, TZZONE_DIR, true);
        if (err != FS_OK) {
            shell_eprintf(sh, "timectl zone install: " TZZONE_BUNDLE ": %s\n", fs_strerror(err));
            return place_failed(sh, p);
        }
        err = stage_commit(p->st);
        if (err != FS_OK) {                  // the target as it was, the staged copy removed
            shell_eprintf(sh, "timectl zone install: " TZZONE_BUNDLE ": %s\n", fs_strerror(err));
            p->active = false;
            shell_job_failed(sh);
            return PLACE_FAILED;
        }
        p->active = false;                  // in place: nothing staged is left to remove
        p->phase = PLACE_REPORT;
        return PLACE_MORE;                  // the report next pass: the commit had this one
    }
    shell_log_change(sh, "timectl zone install: tzdata %s, %u zones, in " TZZONE_BUNDLE,
                     p->found.version, p->found.zones);
    shell_eprintf(sh, "timectl zone install: tzdata %s, %u zones, in " TZZONE_BUNDLE "\n",
                  p->found.version, p->found.zones);
    place_report_zone(sh, p);
    return PLACE_DONE;
}

// Ctrl-C, or the job ending another way: before COMMIT the staged copy is removed.
static void place_cancel(place_t *p) {
    place_stop(p, false);
}

// A gzipped bundle, whole in memory (gz, len bytes; a download, or a file given with --from):
// inflate it into the stage `st` (open), at most TZZONE_SIZE_MAX bytes, in one go (about 17 KB
// today). zlib's decoder is taken only if it leaves HEAP_RESERVE free, as tar and man install do
// (the total free, not the largest block). False (said; the caller aborts the stage) if there
// isn't the memory, `what` isn't gzip or is damaged, it inflates past the cap, or a write fails.
static bool inflate_into(shell_t *sh, const char *what, const uint8_t *gz, size_t len,
                         stage_t *st) {
    size_t need = gz_heap_sram();
    bool room = heap_admits(need + HEAP_RESERVE);
    size_t free_now = heap_free();
    if (!room) {
        shell_eprintf(sh, "timectl zone install: not enough memory to unpack: needs %u KB and keeps "
                          "%u KB free; %u KB free\n", (unsigned)(need / 1024),
                      (unsigned)(HEAP_RESERVE / 1024), (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        return false;
    }
    // On the heap: the decoder must not move (zlib keeps its address), and with the output
    // buffer it is over the frame limit. Small (about 1 KB, fs_write()'s buffer): stays in SRAM,
    // not worth the pool (psram.md §5); zlib's window goes to the pool (gz.h).
    struct {
        gz_t gz;
        uint8_t out[1024];
    } *w = heap_zalloc_in(HEAP_FILES, HEAP_FAST, sizeof(*w));
    if (!w || !gz_init(&w->gz)) {
        shell_eprintf(sh, "timectl zone install: out of memory\n");
        shell_job_failed(sh);
        if (w)
            gz_end(&w->gz);
        heap_release(HEAP_FILES, w);
        return false;
    }
    const char *bad = NULL;                 // why it isn't a bundle
    fs_err_t err = FS_OK;
    size_t total = 0;
    while (!bad && err == FS_OK) {
        size_t made = 0, before = len;
        if (!gz_feed(&w->gz, &gz, &len, w->out, sizeof(w->out), &made)) {
            bad = w->gz.error;
            break;
        }
        if ((total += made) > TZZONE_SIZE_MAX) {
            bad = "over " TZZONE_SIZE_TEXT " unpacked";
            break;
        }
        size_t wrote = 0;
        if (made && (err = fs_write(&st->f, w->out, made, &wrote)) == FS_OK &&
            wrote != made)
            err = FS_NOSPC;                  // card full
        if (!len && !gz_pending(&w->gz))
            break;
        if (!made && len == before)         // no progress (not expected): stop, don't spin
            bad = "the decoder stalled";
    }
    if (!bad && err == FS_OK && !gz_finish(&w->gz))
        bad = w->gz.error;
    if (bad) {
        shell_eprintf(sh, "timectl zone install: %s: not a zone bundle (%s); the card's is "
                          "unchanged\n", what, bad);
        shell_job_failed(sh);
    } else if (err != FS_OK) {
        shell_eprintf(sh, "timectl zone install: staging " TZZONE_BUNDLE ": %s\n", fs_strerror(err));
        shell_job_failed(sh);
    }
    gz_end(&w->gz);
    heap_release(HEAP_FILES, w);
    return !bad && err == FS_OK;
}

typedef enum { FROM_COPY, FROM_BEGIN, FROM_PLACE } from_phase_t;

typedef struct {
    fs_file_t in;                           // the file given
    fs_id_t in_id;                          // only this one is removed at the end
    bool in_open;
    stage_t out;                            // the bundle, staged in /sys/tmp
    char buf[1024];
    size_t got;                             // read into buf, not yet written
    bool gzipped;
    uint64_t size;                          // the file given's
    char src[256];
    char saved[CONFIG_TZ_NAME_MAX + 1];     // the saved zone when the install began
    from_phase_t phase;
    place_t place;
    files_hold_t hold;                      // the files hold (files.h), given back at the end
} from_job_t;

static bool from_end(from_job_t *c) {
    if (c->in_open)
        fs_close(&c->in);
    if (c->phase == FROM_PLACE)
        place_cancel(&c->place);            // nothing if it is done
    else
        stage_abort(&c->out);
    files_release(c->hold);
    heap_release(HEAP_FILES, c);
    return false;
}

// The copy, or the inflate (in one step: at most TZZONE_GZ_MAX in, TZZONE_SIZE_MAX out), into the
// stage. False (said, the job ended) if it fails; true when the stage is complete, or still not.
static bool from_copy(shell_t *sh, from_job_t *c, bool *complete) {
    fs_err_t err = FS_OK;
    *complete = false;
    if (c->gzipped) {
        // The whole file in memory, then inflated as a download is.
        // fs_read()'s buffer: FS_HEAP_FILES (fs/fs.h), keeping the reserve as before
        uint8_t *gz = heap_alloc_or_reclaim_in(HEAP_FILES, FS_HEAP_FILES, (size_t)c->size);
        size_t more = 0;
        bool ok = false;
        if (!gz) {
            shell_eprintf(sh, "timectl zone install: out of memory\n");
            shell_job_failed(sh);
        } else {
            memcpy(gz, c->buf, c->got);
            if (c->got < c->size)
                err = fs_read(&c->in, gz + c->got, (size_t)c->size - c->got, &more);
            if (err != FS_OK) {
                shell_eprintf(sh, "timectl zone install: %s: %s\n", c->src, fs_strerror(err));
                shell_job_failed(sh);
            } else {
                ok = inflate_into(sh, c->src, gz, c->got + more, &c->out);
            }
        }
        heap_release(HEAP_FILES, gz);
        *complete = ok;
        return ok;
    }
    uint64_t t0 = time_us_64();
    while (c->got) {                        // a plain bundle: copied, its first block read already
        size_t wrote = 0;
        err = fs_write(&c->out.f, c->buf, c->got, &wrote);
        if (err == FS_OK && wrote != c->got)
            err = FS_NOSPC;                  // card full
        if (err == FS_OK)
            err = fs_read(&c->in, c->buf, sizeof(c->buf), &c->got);
        if (err != FS_OK) {
            shell_eprintf(sh, "timectl zone install: copying %s: %s\n", c->src, fs_strerror(err));
            shell_job_failed(sh);
            return false;
        }
        if (c->got && !loop_step_more(t0, time_us_64(), TZZONE_STEP_US, 1))
            return true;                    // more next pass
    }
    *complete = true;
    return true;
}

// Removes the file given, if its name is still the file that was read: it can be renamed meanwhile, and
// another put there. A frame of its own for the fs_stat_t.
static __attribute__((noinline)) bool remove_given(const fs_cred_t *who, const from_job_t *c) {
    fs_stat_t st;
    return fs_stat(who, c->src, &st) == FS_OK && st.id.ino == c->in_id.ino &&
           st.id.gen == c->in_id.gen && fs_remove(who, c->src) == FS_OK;
}

static bool from_step(shell_t *sh, void *arg, bool cancel) {
    from_job_t *c = arg;
    if (cancel)
        return from_end(c);
    if (c->phase == FROM_COPY) {
        bool complete;
        if (!from_copy(sh, c, &complete))
            return from_end(c);
        if (!complete)
            return true;
        fs_close(&c->in);
        c->in_open = false;
        c->phase = FROM_BEGIN;
        return true;                        // the check from the next pass
    }
    if (c->phase == FROM_BEGIN) {
        c->phase = FROM_PLACE;              // from_end() cleans up through the place from here
        if (!place_begin(sh, &c->place, &c->out, c->saved))
            return from_end(c);
        return true;
    }
    place_result_t r = place_step(sh, &c->place);
    if (r == PLACE_MORE)
        return true;
    // The file given is the person's (root's: files_cred() is FS_ROOT).
    if (r == PLACE_DONE && strcmp(c->src, TZZONE_BUNDLE) != 0 &&
        remove_given(files_cred(sh), c))
        shell_eprintf(sh, "removed %s\n", c->src);
    return from_end(c);
}

// The file given (`--from`), as FatFs's f_stat() answered for it: FS_OK and its size; FS_NOENT
// for a directory; and a directory named by itself (the root), which the layer answers unnamed,
// FS_INVAL, as f_stat() said (it reads no entry for it), so the words stay. In a
// frame of its own: the fs_stat_t is 296 bytes (stage.c's kind_at()).
static __attribute__((noinline)) fs_err_t stat_given(const fs_cred_t *who, const char *path,
                                                    uint64_t *size) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return err;
    if (st.kind == FS_KIND_DIR)
        return st.name[0] ? FS_NOENT : FS_INVAL;
    *size = st.size;
    return FS_OK;
}

// `timectl zone install --from <file>` (a root shell only: the only one that may name the source
// of a /sys file, docs/design/fs-layout.md §3.1; and the file must be in /sys or /var/conf, where
// only root writes, users.md §8.1): a bundle root put on the card (tools/tz-install.sh puts it in
// /var/conf over SFTP as root and runs this: from_hint()), plain or gzipped (zones.bundle.gz,
// what the download is; told apart by gzip's first two bytes). It is copied (or inflated) into
// /sys/tmp (staged), checked as a download is, and the file given is removed once the bundle is in
// place. A --from file isn't checked against the firmware's hash: it is whatever root put there.
// Not inlined: its path buffer would sit in tzzone_command()'s frame, under the bundle lookups.
static __attribute__((noinline)) void install_from(shell_t *sh, const char *arg) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "timectl zone install --from");
        return;
    }
    char src[256];
    if (!*arg || !path_resolve(sh->cwd, arg, src, sizeof(src))) {
        shell_eprintf(sh, "usage: timectl zone install --from <file>\n");
        shell_job_misused(sh);
        return;
    }
    // The bundle becomes the board's zones, and the file is removed after, wherever it is: root
    // looks at what root installs (permissions.md §7).
    if (!sdcard_mount(sh))
        return;
    files_warn_untrusted(sh, "timectl zone install --from", src);
    // The person's file, read as the console's shell (files_cred(): FS_ROOT).
    const fs_cred_t *who = files_cred(sh);
    uint64_t size = 0;
    fs_err_t err = asdir_check(who, sh->cwd, arg, src);
    if (err == FS_OK)
        err = stat_given(who, src, &size);
    if (err == FS_OK && size > TZZONE_SIZE_MAX) {
        shell_eprintf(sh, "timectl zone install: %s: over " TZZONE_SIZE_TEXT ": not a zone bundle\n",
                      src);
        shell_job_failed(sh);
        return;
    }
    // On the heap, not the stack: the file handles, the stage, the buffer and the place are over
    // the frame limit. A job from here: the copy and the check run in steps (#1033).
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    from_job_t *c = err == FS_OK ? fs_files_zalloc(HEAP_FILES, sizeof(*c)) : NULL;
    if (err == FS_OK && !c) {
        shell_eprintf(sh, "timectl zone install: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    if (err == FS_OK && (err = fs_open(&c->in, who, src, FS_O_READ)) == FS_OK) {
        c->in_open = true;
        err = fs_file_id(&c->in, &c->in_id);
    }
    if (err == FS_OK) {
        err = fs_read(&c->in, c->buf, sizeof(c->buf), &c->got);
    }
    // gzip's first two bytes. A plain bundle never starts with 0x1f: its first line is its
    // version line ("# tzdata ...", time/tzbundle.h).
    bool gzipped = err == FS_OK && c->got >= 2 && (uint8_t)c->buf[0] == 0x1f &&
                   (uint8_t)c->buf[1] == 0x8b;
    bool staged = false;
    if (err != FS_OK) {
        shell_eprintf(sh, "timectl zone install: %s: %s\n", src, fs_strerror(err));
        shell_job_failed(sh);
    } else if (gzipped && size > TZZONE_GZ_MAX) {
        shell_eprintf(sh, "timectl zone install: %s: over %u KB gzipped: not a zone bundle\n", src,
                      TZZONE_GZ_MAX / 1024);
        shell_job_failed(sh);
    } else if ((err = stage_open(&c->out, &FS_SYSTEM, TZZONE_BUNDLE)) != FS_OK) {   // fixed source
        shell_eprintf(sh, "timectl zone install: staging " TZZONE_BUNDLE ": %s\n", fs_strerror(err));
        shell_job_failed(sh);
    } else {
        staged = true;
    }
    if (!staged) {
        if (c) {
            if (c->in_open)
                fs_close(&c->in);
            heap_release(HEAP_FILES, c);
        }
        return;
    }
    strcpy(c->src, src);
    snprintf(c->saved, sizeof(c->saved), "%s", settings()->tz_name);
    c->gzipped = gzipped;
    c->size = size;
    c->hold = files_hold();
    shell_run_job(sh, from_step, c);
}

typedef struct {
    http_req_t *req;
    bool shown;                             // the status line was handled
    char url[128];                          // the gzipped bundle at the firmware's commit
    uint8_t *body;                          // the download: TZZONE_GZ_MAX + 1 bytes (one more
    size_t got;                             // tells a download past the cap)
    stage_t st;                             // the bundle, inflated into /sys/tmp
    bool inflated;                          // the stage complete; the place not begun yet
    place_t *place;                         // inflated: the check and commit, taken once the
                                            // connection and the download's buffer are gone
    char saved[CONFIG_TZ_NAME_MAX + 1];     // the saved zone when the install began
    files_hold_t hold;              // the files hold (files.h), given back at the end
} install_job_t;

static bool install_end(install_job_t *j) {
    if (j->place)
        place_cancel(j->place);             // nothing if it is done
    else if (j->inflated)
        stage_abort(&j->st);                // complete, not yet checked
    heap_release(HEAP_FILES, j->place);
    http_close(j->req);
    heap_release(HEAP_FILES, j->body);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// The SHA-256 of tz/zones.bundle.gz at the firmware's commit: the only bytes a download is
// accepted as (cmake/bundle_hashes.cmake). Weak, so a host test can serve bundles of its own.
__attribute__((weak)) const uint8_t *tzzone_bundle_sha256(void) {
    static const uint8_t sha[WC_SHA256_DIGEST_SIZE] = SOS_TZ_BUNDLE_SHA256;
    return sha;
}

// The download is complete, and the connection closed (its TLS memory given back): check it is
// the commit's bundle and inflate it into the stage, in this step (the inflate takes about 17 KB
// of writes today); the check and commit (place_step()) run in the steps after.
static bool install_done(shell_t *sh, install_job_t *j) {
    http_close(j->req);
    j->req = NULL;
    uint8_t digest[WC_SHA256_DIGEST_SIZE];
    wc_Sha256 sha;
    bool same = wc_InitSha256(&sha) == 0 &&
                wc_Sha256Update(&sha, j->body, (word32)j->got) == 0 &&
                wc_Sha256Final(&sha, digest) == 0 &&
                !memcmp(digest, tzzone_bundle_sha256(), sizeof(digest));
    wc_Sha256Free(&sha);
    if (!same) {
        shell_eprintf(sh, "timectl zone install: %s isn't this firmware's zone bundle (its SHA-256 "
                          "differs); the card's is unchanged\n", j->url);
        shell_job_failed(sh);
        return install_end(j);
    }
    fs_err_t err = stage_open(&j->st, &FS_SYSTEM, TZZONE_BUNDLE);    // the fixed source
    if (err != FS_OK) {
        shell_eprintf(sh, "timectl zone install: staging " TZZONE_BUNDLE ": %s\n", fs_strerror(err));
        shell_job_failed(sh);
        return install_end(j);
    }
    if (!inflate_into(sh, j->url, j->body, j->got, &j->st)) {
        stage_abort(&j->st);
        return install_end(j);
    }
    heap_release(HEAP_FILES, j->body);      // not needed for the check
    j->body = NULL;
    j->inflated = true;
    return true;                            // the check from the next pass
}

// The inflate is done (the step before): take the place and begin the check.
static bool install_place(shell_t *sh, install_job_t *j) {
    // Small (752 B): stays in SRAM, not worth the pool (psram.md §5)
    j->place = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*j->place));
    if (!j->place) {
        shell_eprintf(sh, "timectl zone install: out of memory\n");
        shell_job_failed(sh);
        return install_end(j);              // which removes the staged copy
    }
    if (!place_begin(sh, j->place, &j->st, j->saved))
        return install_end(j);              // said, and the staged copy removed
    return true;
}

static bool install_step(shell_t *sh, void *arg, bool cancel) {
    install_job_t *j = arg;
    if (cancel)
        return install_end(j);
    if (j->place)
        return place_step(sh, j->place) == PLACE_MORE ? true : install_end(j);
    if (j->inflated)
        return install_place(sh, j);
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), TZZONE_STEP_US, round); round++) {
        http_state_t s = http_poll(j->req);
        if (s == HTTP_FAILED) {
            shell_eprintf(sh, "timectl zone install: %s\n", http_error(j->req));
            shell_job_failed(sh);
            return install_end(j);
        }
        if (s < HTTP_BODY)
            return true;
        if (!j->shown) {
            j->shown = true;
            int status = http_response(j->req)->status;
            if (status != 200) {
                if (status == 404) {            // this commit isn't on GitHub: nothing else
                    shell_eprintf(sh, "timectl zone install: no zone bundle for this firmware (%s) "
                                      "on GitHub; build from a pushed commit, or:\n",
                                  sos_version);
                    from_hint(sh);
                } else {
                    shell_eprintf(sh, "timectl zone install: %s: HTTP %d\n", j->url, status);
                }
                shell_job_failed(sh);
                return install_end(j);
            }
            shell_eprintf(sh, "downloading %s\n", j->url);
        }
        int n = http_read(j->req, j->body + j->got, TZZONE_GZ_MAX + 1 - j->got);
        if (n < 0) {
            if (http_poll(j->req) != HTTP_DONE) {
                shell_eprintf(sh, "timectl zone install: %s\n", http_error(j->req));
                shell_job_failed(sh);
                return install_end(j);
            }
            return install_done(sh, j);
        }
        if (n == 0)
            return true;                    // nothing more yet
        j->got += (size_t)n;
        if (j->got > TZZONE_GZ_MAX) {
            shell_eprintf(sh, "timectl zone install: over %u KB: not a zone bundle\n",
                          TZZONE_GZ_MAX / 1024);
            shell_job_failed(sh);
            return install_end(j);
        }
    }
    return true;
}

static void install(shell_t *sh) {
    if (!sdcard_mount(sh))
        return;
    // Small (592 B): stays in SRAM, not worth the pool (psram.md §5)
    install_job_t *j = heap_zalloc_in(HEAP_FILES, HEAP_FAST, sizeof(*j));
    // The download's buffer, held while TLS is open: taken only if it leaves HEAP_RESERVE free
    // (and tls_admit() checks the handshake's own room after it). zlib's decoder comes once the
    // connection is closed (inflate_into()). Filled by http_read()'s copy on core 0's main loop,
    // never by lwIP, and inflated from: FS_HEAP_FILES (fs/fs.h), keeping the reserve as before.
    if (j)
        j->body = heap_alloc_or_reclaim_in(HEAP_FILES, FS_HEAP_FILES, TZZONE_GZ_MAX + 1);
    if (!j || !j->body) {
        shell_eprintf(sh, "timectl zone install: not enough memory for the download (%u KB, keeping "
                          "%u KB free)\n", (TZZONE_GZ_MAX + 1023) / 1024,
                      (unsigned)(heap_reserve() / 1024));
        shell_job_failed(sh);
        if (j)
            heap_release(HEAP_FILES, j);
        return;
    }
    if (!repo_url(sos_version, TZZONE_PATH, j->url, sizeof(j->url))) {
        shell_eprintf(sh, "timectl zone install: no zone bundle to download for this firmware (%s, "
                          "not a commit):\n", sos_version);
        from_hint(sh);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j->body);
        heap_release(HEAP_FILES, j);
        return;
    }
    http_opts_t o = {.method = "GET", .url = j->url, .root = shell_is_root(sh)};
    const char *err = "";
    j->req = http_start(&o, &err);
    if (!j->req) {
        shell_eprintf(sh, "timectl zone install: %s\n", err);
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j->body);
        heap_release(HEAP_FILES, j);
        return;
    }
    snprintf(j->saved, sizeof(j->saved), "%s", settings()->tz_name);
    j->hold = files_hold();
    shell_run_job(sh, install_step, j);
}

#endif

// --- Tab ----------------------------------------------------------------------------------------

#if SOS_HAVE_FILES
typedef struct {
    shell_value_fn fn;
    void *arg;
} tab_t;

static void tab_name(const char *name, void *arg) {
    tab_t *t = arg;
    t->fn(name, NULL, t->arg);
}
#endif

void tzzone_tab(shell_t *sh, shell_value_fn fn, void *arg) {
#if SOS_HAVE_FILES
    fn("list", NULL, arg);
    fn("install", NULL, arg);
#endif
    if (!shell_is_root(sh))                 // setting a zone is root's
        return;
    fn("utc", NULL, arg);
#if SOS_HAVE_FILES
    fs_file_t f;
    if (!sdcard_mounted() || fs_open(&f, &FS_SYSTEM, TZZONE_BUNDLE, FS_O_READ) != FS_OK)
        return;
    tab_t t = {fn, arg};
    if (!too_big(&f))
        tzbundle_names(read_fil, &f, tab_name, &t);
    fs_close(&f);
#endif
}

// --- the command --------------------------------------------------------------------------------

#if SOS_HAVE_FILES
// Is s the word w, alone or followed by a space?
static const char *word(const char *s, const char *w) {
    size_t n = strlen(w);
    if (strncmp(s, w, n) || (s[n] && s[n] != ' '))
        return NULL;
    s += n;
    while (*s == ' ')
        s++;
    return s;
}
#endif

void tzzone_command(shell_t *sh, const char *args) {
    while (*args == ' ')
        args++;
#if SOS_HAVE_FILES
    const char *list_prefix = word(args, "list");
    const char *after_install = word(args, "install");
    if (!*args)
        show(sh);
    else if (list_prefix)
        list(sh, list_prefix);
    else if (after_install && !*after_install)
        install(sh);
    else if (after_install && word(after_install, "--from"))
        install_from(sh, word(after_install, "--from"));
    else if (!strcasecmp(args, "utc"))
        clear(sh);
    else if (strlen(args) > TZBUNDLE_NAME_MAX) {
        shell_eprintf(sh, "not changed: no zone has a name that long\n");
        shell_job_failed(sh);
    } else
        set(sh, args);
#else
    if (!*args) {
        show(sh);
    } else if (!strcasecmp(args, "utc")) {
        clear(sh);
    } else {
        shell_eprintf(sh, "timectl zone: no card on this board to read zones from: only "
                          "'timectl zone utc' (a zone saved before stays in use)\n");
        shell_job_failed(sh);
    }
#endif
}
