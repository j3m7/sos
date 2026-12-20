// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks (cron.h, docs/design/cron.md).

#include "cron/cron.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "cron/cron_port.h"
#include "cron/cron_sched.h"
#include "files/path.h"
#include "shell/words.h"

#define CRON_TAB_MAX (CRON_MAX * (SHELL_LINE_MAX + 48))     // the file's longest
#define CRON_RETRY_US 10000000u     // a table that couldn't be read is read again this often
#define CRON_LOG_PER_SEC 10         // output lines a second, as sos.log's (lua_host.c)
#define CRON_OUT_MAX 120            // a log line of output, after "cron 16: "
#define MARKER_MAGIC 0xC7A50000u    // scratch 5 while a task runs: this | line hash << 8 | number
#define MARKER_MASK 0xFFFF0000u
#define CRON_LUA_GRACE_S 30        // a Lua task asked to stop has this long, then is let go
#define WHAT_SHOWN 60               // the longest part of a task's line in a log message
#define TAB_PATH "/var/conf/cron.tab"
#define TAB_PART TAB_PATH ".part"
#define TAB_OLD TAB_PATH ".old"

typedef enum { LAST_NONE, LAST_OK, LAST_FAILED, LAST_STOPPED, LAST_REFUSED } last_t;

static const char *const last_names[] = {"", "ok", "failed", "stopped", "refused"};

typedef struct {
    bool used;
    bool on;
    cron_sched_t sched;
    uint16_t limit;                 // minutes
    char *what;                     // HEAP_SHELL, its own length
    uint8_t last;                   // last_t: the last run since boot
    int64_t last_at;                // its start, UTC (0: none)
    uint32_t last_secs;
    bool off_said;                  // "skipped: cron is off" logged in this off period
} entry_t;

typedef struct {
    shell_t sh;                     // the runner: bound to cron_io, console = false
    shell_sub_t sub;                // the entry's line, an inner line (#685)
    char what[SHELL_LINE_MAX + 1];  // the line, for messages (sub.line is split into words)
    bool lua;                       // a Lua task (`lua <file>`): no shell, a script on core 1
    uint32_t lua_handle;            // cron_port_lua_start()'s
    uint64_t stop_us;               // when a Lua task was asked to stop
    unsigned num;
    unsigned limit;                 // minutes, the entry's when it started
    uint64_t start_us;
    int64_t start_at;
    char stop[64];                  // why it is being stopped; "" while it runs
    char out[CRON_OUT_MAX + 1];     // output gathered into a line
    size_t out_len;
    unsigned dropped;               // lines not logged (the rate limit)
    log_quota_t quota;
} runner_t;

static entry_t tab[CRON_MAX];       // entry n at tab[n - 1]
static runner_t *run;
static struct {
    uint32_t card;                  // the card the table was read from; 0 none
    const char *unread;             // why the table on that card couldn't be read; NULL: read
    uint64_t unread_us;             //   (retried every CRON_RETRY_US; nothing saved till then)
    bool lines_said;                // a load short of memory logged its lines (not each retry)
    bool marker_checked;
    bool marker_latched;            // the register read (and cleared) at the boot's first poll
    uint32_t boot_marker;           // what it held then, until the first table is checked
    bool boot_done;                 // `at boot` entries have had their turn
    cron_clock_t clock;
    int64_t minute;                 // the UTC minute last ticked
    bool zone_set;
    uint32_t zone;                  // cron_port_zone() at the last tick
    char *kept;                     // HEAP_SHELL: the file's lines that didn't load, as they
    size_t kept_len;                //   are, each with its '\n': written back after the entries
    uint8_t queue[CRON_MAX];        // entries due in the same tick, to start in turn
    unsigned queued;
    uint8_t asked;                  // `cron run`'s entry: started by the next cron_poll(), at the
                                    //   main loop's depth rather than under the typed line
    uint32_t refused_card;          // the card not adopted that the log has said so for
} st = {.minute = -1};

static const char *add_check(const char *what, char *why, size_t size, bool probe);

// --- the table -------------------------------------------------------------------------------

static void entry_clear(entry_t *e) {
    if (e->what)
        heap_release(HEAP_SHELL, e->what);
    memset(e, 0, sizeof(*e));
}

static void what_shown(const char *what, char *buf, size_t size) {
    size_t n = strlen(what);
    if (n <= WHAT_SHOWN)
        snprintf(buf, size, "%s", what);
    else
        snprintf(buf, size, "%.*s...", WHAT_SHOWN - 3, what);
}

static bool entry_set(entry_t *e, const cron_line_t *l) {
    size_t n = strlen(l->what) + 1;
    char *what = heap_alloc(HEAP_SHELL, n);
    if (!what)
        return false;
    memcpy(what, l->what, n);
    entry_clear(e);
    e->used = true;
    e->on = l->on;
    e->sched = l->sched;
    e->limit = (uint16_t)l->limit;
    e->what = what;
    return true;
}

// The table file; with none, the one a save cut short left aside (tab_write()). Its length,
// 0 with neither, or -1 (*why).
static int tab_read(char *buf, size_t size, const char **why) {
    int n = cron_port_read(TAB_PATH, buf, size, why);
    if (n != CRON_FILE_NONE)
        return n;
    n = cron_port_read(TAB_OLD, buf, size, why);
    if (n == CRON_FILE_NONE)
        return 0;
    if (n >= 0)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "cron: /var/conf/cron.tab is missing (a save was cut short): cron.tab.old read");
    return n;
}

// The whole table into the file. A crash at any step leaves cron.tab, or no cron.tab and the
// one before it as cron.tab.old, which tab_read() then reads: .part written, cron.tab renamed
// .old (an .old an earlier save left removed first; with no cron.tab, as after such a crash, the
// .old stays until the new one is in place), .part renamed cron.tab, .old removed.
static const char *tab_write(const char *buf, size_t len) {
    const char *why = cron_port_write(TAB_PART, buf, len);
    if (why) {
        cron_port_unlink(TAB_PART);
        return why;
    }
    int r = cron_port_rename(TAB_PATH, TAB_OLD);
    if (r < 0 && r != CRON_FILE_NONE && cron_port_unlink(TAB_OLD) != -1)
        r = cron_port_rename(TAB_PATH, TAB_OLD);
    if (r < 0 && r != CRON_FILE_NONE) {
        cron_port_unlink(TAB_PART);
        return "the old table can't be moved aside";
    }
    if (cron_port_rename(TAB_PART, TAB_PATH) != 0) {
        if (r == 0)
            cron_port_rename(TAB_OLD, TAB_PATH);
        cron_port_unlink(TAB_PART);
        return "can't be renamed into place";
    }
    cron_port_unlink(TAB_OLD);
    return NULL;
}

static void kept_clear(void) {
    if (st.kept)
        heap_release(HEAP_SHELL, st.kept);
    st.kept = NULL;
    st.kept_len = 0;
}

// A kept line into the log as it is (in pieces, past a log line's length), as it is dropped.
static void kept_log(const char *line, size_t len, const char *why) {
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: a line that didn't load dropped from "
            "/var/conf/cron.tab (%s); it was:", why);
    for (size_t at = 0; at < len || !at; at += CRON_OUT_MAX) {
        size_t n = len - at < CRON_OUT_MAX ? len - at : CRON_OUT_MAX;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron:   %.*s", (int)n, line + at);
        if (!len)
            break;
    }
}

static void kept_drop_all(const char *why) {
    for (const char *k = st.kept; k && *k;) {
        const char *end = strchr(k, '\n');
        size_t len = end ? (size_t)(end - k) : strlen(k);
        kept_log(k, len, why);
        k += len + (end ? 1 : 0);
    }
    kept_clear();
}

// A kept line's number: what it starts with, if that is one (else 0).
static unsigned kept_num(const char *line) {
    unsigned n = 0;
    int digits = 0;
    while (*line >= '0' && *line <= '9' && digits < 3) {
        n = n * 10 + (unsigned)(*line++ - '0');
        digits++;
    }
    return digits && (*line == ' ' || *line == '\t') ? n : 0;
}

// A table that can't be read (a card error, no memory) leaves no entries, and is read again
// every CRON_RETRY_US: until then nothing is saved, or the next save would write the empty
// table over the file (#770). Said in the log once, and when a later read works.
static void table_load(void) {
    for (int i = 0; i < CRON_MAX; i++)
        entry_clear(&tab[i]);
    kept_clear();
    st.queued = 0;                  // numbers of the table before: not this one's entries
    st.asked = 0;
    bool retry = st.unread != NULL;
    st.unread_us = shell_now_us();
    // DMA target: fs_read's buffer (psram.md §3.2)
    char *buf = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, CRON_TAB_MAX + 1);
    const char *why = "not enough memory";
    int len = buf ? tab_read(buf, CRON_TAB_MAX, &why) : -1;
    if (len < 0) {
        if (buf)
            heap_release(HEAP_SHELL, buf);
        if (!why)
            why = "can't be read";
        if (!retry)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: /var/conf/cron.tab: %s; no entries "
                    "until it can be read (tried again every %u s; nothing is saved till then)",
                    why, (unsigned)(CRON_RETRY_US / 1000000u));
        st.unread = why;
        return;
    }
    buf[len] = 0;
    // Lines that don't load are moved to the start of buf (never past where the reading is), to
    // be kept as they are.
    size_t kept = 0;
    unsigned lineno = 0, loaded = 0;
    bool short_of_memory = false;   // an entry that didn't load for memory alone
    for (char *line = buf; *line;) {
        char *end = strchr(line, '\n');
        if (end)
            *end = 0;
        lineno++;
        size_t n = strlen(line);
        if (n && line[n - 1] == '\r')
            line[--n] = 0;
        if (*line) {
            cron_line_t l;
            char bad[128];
            const char *no = NULL;
            if (!cron_line_parse(line, &l, bad, sizeof(bad)))
                no = bad;
            else if (strlen(l.what) > SHELL_LINE_MAX)
                no = "the command line is too long";
            else if (tab[l.num - 1].used)
                no = snprintf(bad, sizeof(bad), "entry %u twice", l.num) > 0 ? bad : "twice";
            else
                no = add_check(l.what, bad, sizeof(bad), false);
            if (!no && !entry_set(&tab[l.num - 1], &l)) {
                no = "not enough memory";
                short_of_memory = true;
            }
            if (no) {
                if (!(retry && st.lines_said))
                    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                            "cron: /var/conf/cron.tab:%u: %s; not loaded (the line is kept as it "
                            "is)", lineno, no);
                memmove(buf + kept, line, n);
                kept += n;
                buf[kept++] = '\n';
            } else
                loaded++;
        }
        if (!end)
            break;
        line = end + 1;
    }
    // A good entry short of memory would not run till the next load, and the lines not loaded
    // that can't be kept would be dropped by the next save: either way the table counts as
    // unread, read again every CRON_RETRY_US with nothing saved till then (#889). Its entries go
    // too, as for a table not read at all, freeing memory for the next try. So the kept lines
    // are only ever lines that are bad in themselves.
    const char *partial = short_of_memory ? "not enough memory for its entries" : NULL;
    if (!partial && kept && !(st.kept = heap_alloc(HEAP_SHELL, kept + 1)))
        partial = "not enough memory to keep the lines that didn't load";
    if (partial) {
        heap_release(HEAP_SHELL, buf);
        for (int i = 0; i < CRON_MAX; i++)
            entry_clear(&tab[i]);
        st.unread = partial;
        st.lines_said = true;
        if (!retry)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: /var/conf/cron.tab: %s; no entries "
                    "until it can be read (tried again every %u s; nothing is saved till then)",
                    partial, (unsigned)(CRON_RETRY_US / 1000000u));
        return;
    }
    if (kept) {
        memcpy(st.kept, buf, kept);
        st.kept[kept] = 0;
        st.kept_len = kept;
    }
    heap_release(HEAP_SHELL, buf);
    if (retry)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: /var/conf/cron.tab read on a later try");
    st.unread = NULL;
    st.lines_said = false;
    if (loaded)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron: %u entr%s loaded%s", loaded,
                loaded == 1 ? "y" : "ies", cron_port_off() ? "; off (cron on turns it on)" : "");
}

// The table into the file, the lines that didn't load after it: NULL, or why not.
static const char *table_save(void) {
    if (st.unread)
        return "the table on the card couldn't be read, so it isn't changed (cron tries again; "
               "see the log)";
    // DMA target: fs_write's buffer (psram.md §3.2)
    char *buf = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, CRON_TAB_MAX + 1);
    if (!buf)
        return "not enough memory";
    size_t len = 0;
    for (int i = 0; i < CRON_MAX; i++) {
        const entry_t *e = &tab[i];
        if (!e->used)
            continue;
        cron_line_t l = {.num = (unsigned)i + 1, .sched = e->sched, .limit = e->limit,
                         .on = e->on, .what = e->what};
        int n = cron_line_format(&l, buf + len, CRON_TAB_MAX - len);
        if (n < 0 || (size_t)n + 1 >= CRON_TAB_MAX - len) {
            heap_release(HEAP_SHELL, buf);
            return "the table is too long";
        }
        len += (size_t)n;
        buf[len++] = '\n';
    }
    if (st.kept_len > CRON_TAB_MAX - len) {
        // The lines that didn't load never stop a save (a crash's disable among them): they
        // go, each into the log first as it was.
        kept_drop_all("no room in the file beside the entries");
    }
    if (st.kept_len)
        memcpy(buf + len, st.kept, st.kept_len);
    len += st.kept_len;
    const char *why = tab_write(buf, len);
    heap_release(HEAP_SHELL, buf);
    return why;
}

// --- the runner's channel: output into the log -------------------------------------------------

static bool quota_full(const log_quota_t *q) {
    return q->count >= CRON_LOG_PER_SEC && shell_now_us() - q->window_us < 1000000u;
}

static void out_line(runner_t *r) {
    if (!r->out_len)
        return;
    r->out[r->out_len] = 0;
    r->out_len = 0;
    if (!log_quota_take(&r->quota, CRON_LOG_PER_SEC)) {
        r->dropped++;
        return;
    }
    if (r->dropped) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron %u: ... (%u line%s not logged)", r->num,
                r->dropped, r->dropped == 1 ? "" : "s");
        r->dropped = 0;
    }
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron %u: %s", r->num, r->out);
}

static void cron_write(void *ctx, const char *buf, int len) {
    runner_t *r = ctx;
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c == '\n') {
            out_line(r);
            continue;
        }
        if (c == '\r')
            continue;
        r->out[r->out_len++] = (c < 0x20 || c == 0x7f) ? '.' : (char)c;
        if (r->out_len == CRON_OUT_MAX)         // a long line goes on in the next log line
            out_line(r);
    }
}

static int cron_read(void *ctx, char *buf, int len) {
    (void)ctx;
    (void)buf;
    (void)len;
    return 0;
}

// Room for a few lines while the rate limit lets them through; none once it doesn't, so that
// commands that pace themselves wait (as for a slow terminal) instead of losing lines.
static int cron_space(void *ctx) {
    runner_t *r = ctx;
    if (quota_full(&r->quota))
        return 0;
    return 4 * CRON_OUT_MAX;
}

static int cron_columns(void *ctx) {
    (void)ctx;
    return -1;
}

static const shell_io_t cron_io = {
    .name = "cron",
    .read = cron_read,
    .write = cron_write,
    .logout = NULL,
    .crlf = false,
    .console = false,
    .write_space = cron_space,
    .columns = cron_columns,
};

// --- running a task ----------------------------------------------------------------------------

bool cron_is_runner(const shell_t *sh) {
    return sh && sh->io == &cron_io;
}

bool cron_restart_allowed(shell_t *sh, const char *what) {
    if (cron_is_runner(sh) || shell_is_root(sh))
        return true;
    shell_refuse_root(sh, what);
    return false;
}

bool cron_reboot_refused(const shell_t *sh, unsigned *up_s) {
    uint64_t up = shell_now_us() / 1000000;
    *up_s = up > UINT32_MAX ? UINT32_MAX : (unsigned)up;
    return cron_is_runner(sh) && up < CRON_REBOOT_MIN_S;
}

// The crash marker of entry n: the magic, 8 bits of its line's FNV-1a hash and its number.
static uint32_t marker_of(unsigned n) {
    uint32_t h = 2166136261u;
    for (const char *c = tab[n - 1].what ? tab[n - 1].what : ""; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    return MARKER_MAGIC | ((h ^ h >> 8 ^ h >> 16 ^ h >> 24) & 0xffu) << 8 | n;
}

bool cron_task_running(void) {
    return run != NULL;
}

static void runner_free(void) {
    runner_t *r = run;
    run = NULL;
    if (!r->lua) {
        shell_end(&r->sh);
        shell_forget(&r->sh);
        cron_port_shell_gone(&r->sh);
    }
    heap_release(HEAP_SHELL, r);
    cron_port_set_marker(0);
}

// The task has ended: `last` and, for a failure, how (" (it asks a question)").
static void task_finish(last_t last, const char *how) {
    runner_t *r = run;
    out_line(r);
    if (r->dropped) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron %u: ... (%u line%s not logged)", r->num,
                r->dropped, r->dropped == 1 ? "" : "s");
        r->dropped = 0;
    }
    uint32_t secs = (uint32_t)((shell_now_us() - r->start_us) / 1000000u);
    if (r->stop[0])
        last = LAST_STOPPED;
    char shown[WHAT_SHOWN + 1];
    what_shown(r->what, shown, sizeof(shown));
    log_msg(SOS_LOG_DAEMON | (last == LAST_OK ? SOS_LOG_NOTICE : SOS_LOG_WARNING),
            "cron: entry %u '%s' ended: %s%s%s%s after %lu s", r->num, shown, last_names[last],
            r->stop[0] ? " (" : "", r->stop, r->stop[0] ? ")" : how, (unsigned long)secs);
    entry_t *e = &tab[r->num - 1];
    if (e->used) {
        e->last = (uint8_t)last;
        e->last_at = r->start_at;
        e->last_secs = secs;
    }
    runner_free();
}

static void task_end(shell_sub_result_t res) {
    task_finish(res == SHELL_SUB_DONE ? LAST_OK : LAST_FAILED,
                res == SHELL_SUB_ASKED    ? " (it asks a question)"
                : res == SHELL_SUB_SCREEN ? " (it needs the screen)"
                                          : "");
}

#define LUA_TASK_USE "a Lua task is 'lua " LUA_OPTS_USE " <file>', nothing else"

// `lua [-p] [-m <size>] <file>` (the options as the lua command takes them, lua_opts.h): NULL with
// the options in *o and the file's path, resolved from "/", in path, and the file as typed in
// file[] (for messages; may be NULL). Otherwise why it isn't a Lua task: LUA_TASK_USE, or what is
// wrong with an option ("-m: the size must be from 16K to 8M").
static const char *lua_line(const char *what, char *path, size_t size, lua_opts_t *o, char *file,
                            size_t file_cap) {
    char text[SHELL_LINE_MAX + 1];
    snprintf(text, sizeof(text), "%s", what);
    words_t w;
    if (words_split(text, &w) || w.n < 2 || !w.v[0] || strcmp(w.v[0], "lua"))
        return LUA_TASK_USE;
    for (int i = 0; i < w.n; i++)               // words only: an operator (|, >) is a NULL word
        if (!w.v[i])
            return LUA_TASK_USE;
    int at = 1;
    const char *bad = lua_opts_take(w.n, w.v, &at, o);
    if (bad)
        return bad;
    if (at != w.n - 1 || w.v[at][0] == '-')     // one file, after the options, and nothing else
        return LUA_TASK_USE;
    if (file)
        snprintf(file, file_cap, "%s", w.v[at]);
    return path_resolve("/", w.v[at], path, size) ? NULL : LUA_TASK_USE;
}

// The crash marker as this boot found it, read once and cleared at once, card or not: a marker
// left by a reset that wasn't a crash (`reboot` during a task) or a boot without a card can't wait
// for a later crash and disable an entry that had nothing to do with it (#772). At the boot's
// first poll, before any task can set its own marker.
static void latch_marker(void) {
    if (!st.marker_latched) {
        st.marker_latched = true;
        st.boot_marker = cron_port_marker();
        cron_port_set_marker(0);
    }
}

// Starts entry n now; a refusal (no memory, a Lua script that can't start) is logged.
static void task_start(unsigned n) {
    // Nothing runs from a card that isn't adopted (docs/design/permissions.md §6), root's
    // entries or anyone's, `cron run` too: said once a card.
    if (!cron_port_card_adopted()) {
        uint32_t card = cron_port_card();
        if (st.refused_card != card)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: no entry runs from this card: it "
                    "isn't adopted ('sd info'); entry %u and the others are skipped", n);
        st.refused_card = card;
        return;
    }
    latch_marker();
    loop_due_now();                 // its first step, or the next in the queue
    entry_t *e = &tab[n - 1];
    char shown[WHAT_SHOWN + 1];
    what_shown(e->what, shown, sizeof(shown));
    // Bulk (docs/design/psram.md §5), though it embeds a shell (§3.3 keeps shells internal): this
    // one is never typed into (cron_io reads nothing, console false), its line is the table's from
    // the card, and its output goes to the log through out[], so nothing secret enters it:
    // shell_end()'s wipe is every shell's teardown, here of buffers nothing typed into. No member
    // is a file's buffer (§3.2), and it is used on the main loop only, a Lua task's script on
    // core 1 being reached through lua_handle, never through the block. Unlike heap_zalloc(), a
    // fallback keeps SRAM's reserve (§4.3): a task refused there is logged and shown as refused,
    // as one refused for memory always was.
    runner_t *r = heap_zalloc_in(HEAP_SHELL, HEAP_BULK, sizeof(*r));
    if (!r) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "cron: entry %u '%s' refused: not enough memory", n, shown);
        e->last = LAST_REFUSED;
        e->last_at = cron_port_now();
        e->last_secs = 0;
        return;
    }
    run = r;
    r->num = n;
    r->limit = e->limit;
    snprintf(r->what, sizeof(r->what), "%s", e->what);
    r->start_us = shell_now_us();
    r->start_at = cron_port_now();
    char path[SHELL_PATH_MAX];
    lua_opts_t o;
    if (!lua_line(r->what, path, sizeof(path), &o, NULL, 0)) {
        r->lua = true;
        char tag[16];
        snprintf(tag, sizeof(tag), "cron %u", n);
        const char *why = cron_port_lua_start(path, tag, &o, &r->lua_handle);
        if (why) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u '%s' refused: %s", n, shown,
                    why);
            e->last = LAST_REFUSED;
            e->last_at = r->start_at;
            e->last_secs = 0;
            runner_free();
            return;
        }
        cron_port_set_marker(marker_of(n));
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron: entry %u '%s' started", n, shown);
        return;
    }
    shell_bind(&r->sh, &cron_io, r);
    cron_port_set_marker(marker_of(n));
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron: entry %u '%s' started", n, shown);
    shell_sub_result_t res = shell_sub_start(&r->sh, &r->sub, r->what);
    if (res != SHELL_SUB_RUNS)
        task_end(res);
}

// Ends the running task, saying why. A shell task ends now; a Lua task is asked to stop and ends
// at a later task_step(), once its script has.
static void task_stop(const char *why) {
    if (!run || run->stop[0])
        return;
    snprintf(run->stop, sizeof(run->stop), "%s", why);
    if (run->lua) {
        run->stop_us = shell_now_us();
        cron_port_lua_stop(run->lua_handle);
        return;
    }
    run->sh.stop_why = run->stop;
    shell_sub_step(&run->sh, &run->sub, true);
    run->sh.stop_why = NULL;
    task_end(SHELL_SUB_FAILED);
}

static void task_step(void) {
    unsigned limit = run->limit;
    if (shell_now_us() - run->start_us >= (uint64_t)limit * 60u * 1000000u) {
        char why[40];
        snprintf(why, sizeof(why), "the time limit (%u min)", limit);
        task_stop(why);
        if (!run || !run->lua)
            return;
    }
    if (run->lua) {
        // Only this task's handle, read every pass: the end is taken at the pass after the
        // script's, before another script could start and end (an old handle then reads FAILED).
        int state = cron_port_lua_state(run->lua_handle);
        if (state != CRON_LUA_RUNNING) {
            task_finish(state == CRON_LUA_OK ? LAST_OK : LAST_FAILED, "");
            return;
        }
        // A script stuck where the stop can't reach (a long C call) doesn't hold the schedule:
        // after a grace period cron lets it go, and the script runs on as Lua's (later Lua
        // entries are refused while it does; core 1 isn't reset from here).
        if (run->stop[0] && shell_now_us() - run->stop_us >= CRON_LUA_GRACE_S * 1000000ull) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                    "cron: entry %u didn't stop within %d s: Lua is still running it ('lua ps', "
                    "'lua stop')", run->num, CRON_LUA_GRACE_S);
            run->stop[0] = 0;       // failed, not stopped: it never did
            task_finish(LAST_FAILED, " (it didn't stop)");
        }
        return;
    }
    run->sh.job.wait = (shell_wait_t){0};
    shell_sub_result_t res = shell_sub_step(&run->sh, &run->sub, false);
    if (res != SHELL_SUB_RUNS)
        task_end(res);
    else
        shell_job_due(&run->sh);        // stepped every pass; the passes come as its wait says
}

// Entry n is skipped while cron is off: said once per entry in an off period.
static void off_skip(unsigned n) {
    entry_t *e = &tab[n - 1];
    if (e->off_said)
        return;
    e->off_said = true;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "cron: entry %u skipped: cron is off (said once until cron is on again)", n);
}

// Entry n is due in this tick: queued to start in turn after the others due in it (§6.1), or
// skipped, said, if a task from an earlier tick still runs.
static void due(unsigned n) {
    if (cron_port_off()) {
        off_skip(n);
        return;
    }
    for (unsigned i = 0; i < st.queued; i++)
        if (st.queue[i] == n) {
            if (run)                // an earlier tick's turn is still to come
                log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                        "cron: entry %u is due again: already waiting to run", n);
            return;
        }
    if (run) {                      // a task of an earlier tick (queue_start() ran first)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: entry %u skipped: entry %u is still running",
                n, run->num);
        return;
    }
    st.queue[st.queued++] = (uint8_t)n;
}

static void queue_drop(unsigned n) {
    unsigned k = 0;
    for (unsigned i = 0; i < st.queued; i++)
        if (st.queue[i] != n)
            st.queue[k++] = st.queue[i];
    st.queued = k;
}

// The next of a tick's due entries, while nothing runs: still there and on, cron still on.
static void queue_start(void) {
    while (!run && st.queued) {
        unsigned n = st.queue[0];
        queue_drop(n);
        if (!tab[n - 1].used || !tab[n - 1].on)
            continue;
        if (cron_port_off())
            off_skip(n);
        else
            task_start(n);
    }
}

// --- the tick ----------------------------------------------------------------------------------

// The marker latched at boot (cron_poll()): an entry that was running when this boot's crash
// reset came is disabled, if the table has it with the same line (not another card's entry of
// that number, #772).
static void check_marker(void) {
    uint32_t m = st.boot_marker;
    const char *crash = cron_port_crash();
    st.boot_marker = 0;
    if ((m & MARKER_MASK) != MARKER_MAGIC || !crash)
        return;
    unsigned n = m & 0xffu;
    if (n < 1 || n > CRON_MAX || !tab[n - 1].used || m != marker_of(n))
        return;
    tab[n - 1].on = false;
    const char *why = table_save();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
            "cron: entry %u was running at the crash (%s): disabled ('cron run %u' tries it, "
            "'cron enable %u' puts it back)%s%s",
            n, crash, n, n, why ? "; not saved: " : "", why ? why : "");
}

// The loop's next pass by cron's next time but the minute (wake-on-event.md §2.1): the table's
// retry, the task's limit, a Lua task's stop grace. A Lua task's end wakes the loop (core 1).
static void poll_due(void) {
    if (st.unread)
        loop_due(st.unread_us + CRON_RETRY_US);
    if (!run)
        return;
    loop_due(run->start_us + (uint64_t)run->limit * 60u * 1000000u);
    if (run->lua && run->stop[0])
        loop_due(run->stop_us + CRON_LUA_GRACE_S * 1000000ull);
}

void cron_poll(void) {
    latch_marker();
    uint32_t card = cron_port_card();
    if (card && (card != st.card ||
                 (st.unread && shell_now_us() - st.unread_us >= CRON_RETRY_US))) {
        if (card != st.card)
            st.unread = NULL;       // another card: said again if it can't be read either
        st.card = card;
        table_load();
        if (!st.marker_checked && !st.unread) {
            st.marker_checked = true;
            check_marker();
        }
    }
    if (run)
        task_step();
    if (!run && st.asked) {         // `cron run`, even when the entry or cron is off
        unsigned n = st.asked;
        st.asked = 0;
        task_start(n);
    }
    queue_start();
    if (!cron_port_off())
        for (int i = 0; i < CRON_MAX; i++)
            tab[i].off_said = false;
    poll_due();
    if (!cron_port_clock_checked()) {
        st.clock.set = false;
        st.minute = -1;
        return;
    }
    loop_due(cron_port_next_minute_us());   // the next minute's tick
    int64_t now = cron_port_now();
    int64_t minute = now >= 0 ? now / 60 : -1 - (-1 - now) / 60;
    if (minute == st.minute)
        return;
    st.minute = minute;
    int64_t local = now + cron_port_offset(now);
    // A new zone moves local time by up to a day either way: the tick starts again from it, as
    // after a clock step, rather than run a day's entries or none for hours (DST, the same
    // rule, isn't a new zone: cron_tick()'s repeat and gap rules cover it).
    uint32_t zone = cron_port_zone();
    if (!st.zone_set || zone != st.zone) {
        st.zone_set = true;
        st.zone = zone;
        st.clock.set = false;
    }
    if (!st.boot_done && st.card && !st.unread) {
        st.boot_done = true;
        for (unsigned n = 1; n <= CRON_MAX; n++)
            if (tab[n - 1].used && tab[n - 1].on && tab[n - 1].sched.kind == CRON_BOOT)
                due(n);
    }
    int64_t from, to;
    if (cron_tick(&st.clock, now, local, &from, &to))
        for (unsigned n = 1; n <= CRON_MAX; n++)
            if (tab[n - 1].used && tab[n - 1].on && cron_due(&tab[n - 1].sched, from, to))
                due(n);
    queue_start();
}

void cron_reset(void) {
    if (run) {
        if (run->lua)
            cron_port_lua_stop(run->lua_handle);
        else
            shell_sub_step(&run->sh, &run->sub, true);
        runner_free();
    }
    for (int i = 0; i < CRON_MAX; i++)
        entry_clear(&tab[i]);
    kept_clear();
    memset(&st, 0, sizeof(st));
    st.minute = -1;
}

const char *cron_switch_all_off(unsigned *count) {
    *count = 0;
    uint32_t card = cron_port_card();
    if (!card)
        return "no card is mounted";
    if (run)
        return "a task is running";
    // The table as the card has it now, read again: this is the file about to change.
    st.card = card;
    st.unread = NULL;
    table_load();
    if (st.unread)
        return st.unread;
    // Lines that didn't load are kept as they are, and can't be switched off in their text (what
    // is wrong with one decides where its "on" is, if it has one): a card with any is refused,
    // since a later change (a file it names) might make one run. The log has each (table_load()).
    if (st.kept_len)
        return "/var/conf/cron.tab has lines that don't load (the log says which): root fixes or "
               "removes them, then runs 'sd adopt' again";
    unsigned off = 0;
    for (int i = 0; i < CRON_MAX; i++)
        if (tab[i].used && tab[i].on) {
            tab[i].on = false;
            off++;
        }
    if (!off)
        return NULL;
    const char *why = table_save();
    if (why) {
        table_load();                           // as it was: the file is unchanged
        return why;
    }
    *count = off;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: sd adopt switched off %u entr%s", off,
            off == 1 ? "y" : "ies");
    return NULL;
}

// --- the command -------------------------------------------------------------------------------

// The next run of an entry, as shown: "2026-12-03 03:15 CET", "at the next boot", ...
static void next_shown(const entry_t *e, char *buf, unsigned size) {
    if (e->sched.kind == CRON_BOOT) {
        snprintf(buf, size, "at the next boot");
        return;
    }
    if (!cron_port_clock_checked()) {
        snprintf(buf, size, "when the clock is checked");
        return;
    }
    int64_t now = cron_port_now(), next;
    if (!cron_next(&e->sched, now + cron_port_offset(now), &next)) {
        snprintf(buf, size, "never");
        return;
    }
    int64_t a = next - cron_port_offset(now);   // local to UTC, then with the offset then
    int64_t t = next - cron_port_offset(a);
    if (t + cron_port_offset(t) != next) {
        // A time a DST change skips runs at the change (§5.3): the first minute whose local
        // time reaches it, between the two readings.
        int64_t lo = a < t ? a : t, hi = a < t ? t : a;
        // In whole minutes, at least one a step: a zone's change needn't be whole minutes, and a
        // half that rounds down to none would never end (#773).
        while (hi - lo > 60) {
            int64_t mid = lo + ((hi - lo) / 60 + 1) / 2 * 60;
            if (mid + cron_port_offset(mid) >= next)
                hi = mid;
            else
                lo = mid;
        }
        t = hi;     // keeps an endpoint's seconds when an offset isn't whole minutes: shown
    }               // to the minute, so it reads the same
    cron_port_show(t, buf, size);
}

static void secs_shown(uint32_t s, char *buf, size_t size) {
    if (s < 60)
        snprintf(buf, size, "%lu s", (unsigned long)s);
    else if (s < 3600)
        snprintf(buf, size, "%lu min %lu s", (unsigned long)(s / 60), (unsigned long)(s % 60));
    else
        snprintf(buf, size, "%lu h %lu min", (unsigned long)(s / 3600),
                 (unsigned long)(s / 60 % 60));
}

static void list(shell_t *sh) {
    bool any = false;
    for (unsigned n = 1; n <= CRON_MAX; n++) {
        const entry_t *e = &tab[n - 1];
        if (!e->used)
            continue;
        any = true;
        cron_line_t l = {.num = n, .sched = e->sched, .limit = e->limit, .on = e->on,
                         .what = e->what};
        char line[SHELL_LINE_MAX + 64];
        cron_line_format(&l, line, sizeof(line));
        shell_printf(sh, "%s\n", line);
        char next[48] = "-";
        if (e->on)
            next_shown(e, next, sizeof(next));
        if (run && run->num == n)
            shell_printf(sh, "    running now; next: %s\n", next);
        else if (e->last) {
            char at[48], secs[24];
            cron_port_show(e->last_at, at, sizeof(at));
            secs_shown(e->last_secs, secs, sizeof(secs));
            shell_printf(sh, "    next: %s; last: %s, %s after %s\n", next, at,
                         last_names[e->last], secs);
        } else
            shell_printf(sh, "    next: %s\n", next);
    }
    for (const char *k = st.kept; k && *k;) {
        const char *end = strchr(k, '\n');
        int len = end ? (int)(end - k) : (int)strlen(k);
        shell_printf(sh, "not loaded, kept in the file: %.*s\n", len > 100 ? 100 : len, k);
        any = true;
        k = end ? end + 1 : k + len;
    }
    if (st.unread)
        shell_eprintf(sh, "cron: /var/conf/cron.tab couldn't be read (%s): no entries until it "
                          "can be (tried again every %u s), and no changes\n",
                      st.unread, (unsigned)(CRON_RETRY_US / 1000000u));
    else if (!any)
        shell_eprintf(sh, "cron: no entries ('cron add' adds one; 'man cron')\n");
}

static void status(shell_t *sh) {
    shell_eprintf(sh, "cron: %s\n", cron_port_off()                ? "off (cron on turns it on)"
                                   : !cron_port_clock_checked() ? "on, waiting for the clock"
                                                                  : "on");
    if (run) {
        unsigned limit = run->limit;
        uint32_t secs = (uint32_t)((shell_now_us() - run->start_us) / 1000000u);
        uint32_t left = limit * 60u > secs ? limit * 60u - secs : 0;
        char shown[WHAT_SHOWN + 1], ran[24], rest[24];
        what_shown(run->what, shown, sizeof(shown));
        secs_shown(secs, ran, sizeof(ran));
        secs_shown(left, rest, sizeof(rest));
        shell_printf(sh, "running: entry %u '%s' for %s, %s left\n", run->num, shown, ran, rest);
    } else
        shell_printf(sh, "running: nothing\n");
    if (st.asked)
        shell_printf(sh, "queued by cron run: entry %u\n", st.asked);
    for (unsigned i = 0; i < st.queued; i++)
        shell_printf(sh, "%s%u%s", i ? ", " : "waiting, due in the same minute: entry ",
                     st.queue[i], i + 1 == st.queued ? "\n" : "");
    // The next due runs, soonest first: at most three.
    if (cron_port_off() || !cron_port_clock_checked())
        return;
    int64_t now = cron_port_now(), local = now + cron_port_offset(now);
    bool shown_n[CRON_MAX] = {0};
    for (int k = 0; k < 3; k++) {
        int best = -1;
        int64_t best_t = 0;
        for (int i = 0; i < CRON_MAX; i++) {
            int64_t t;
            if (!tab[i].used || !tab[i].on || shown_n[i] || !cron_next(&tab[i].sched, local, &t))
                continue;
            if (best < 0 || t < best_t) {
                best = i;
                best_t = t;
            }
        }
        if (best < 0)
            break;
        shown_n[best] = true;
        char when[48], shown[WHAT_SHOWN + 1];
        next_shown(&tab[best], when, sizeof(when));
        what_shown(tab[best].what, shown, sizeof(shown));
        shell_printf(sh, "next: %s, entry %d '%s'\n", when, best + 1, shown);
    }
}

// "3" -> 3, for an entry that exists; else 0, said.
static unsigned entry_arg(shell_t *sh, int argc, char **argv) {
    if (argc != 3) {
        shell_eprintf(sh, "usage: cron %s <n>\n", argv[1]);
        return 0;
    }
    char *end;
    unsigned long n = strtoul(argv[2], &end, 10);
    if (*end || !*argv[2] || n < 1 || n > CRON_MAX || !tab[n - 1].used) {
        shell_eprintf(sh, "cron: no entry %s\n", argv[2]);
        return 0;
    }
    return (unsigned)n;
}

static bool saved(shell_t *sh) {
    const char *why = table_save();
    if (why)
        shell_eprintf(sh, "cron: /var/conf/cron.tab not written: %s\n", why);
    return !why;
}

// The words after `--` as one line: a single word as it is (`-- 'ls | grep x'`) but for leading
// spaces; several joined with spaces, each with a space, an operator, a quote or a backslash in
// it quoted again (inside '...' a backslash is literal, #774).
static const char *what_join(char **argv, int argc, char *buf, size_t size) {
    if (argc == 1) {
        // Without the spaces before it, which a load skips (cron_line_parse()): the line in RAM
        // is then the one a reload gives, and the crash marker's hash of it matches (#890).
        const char *w = argv[0] + strspn(argv[0], " ");
        snprintf(buf, size, "%s", w);
        return strlen(w) < size ? NULL : "the line is too long";
    }
    size_t n = 0;
    for (int i = 0; i < argc; i++) {
        bool quote = strpbrk(argv[i], " \t|>\"'&\\") != NULL || !*argv[i];
        if (quote && strchr(argv[i], '\''))
            return "a word with a ' in it: quote the whole line instead";
        int k = snprintf(buf + n, size - n, "%s%s%s%s", i ? " " : "", quote ? "'" : "", argv[i],
                         quote ? "'" : "");
        if (k < 0 || (size_t)k >= size - n)
            return "the line is too long";
        n += (size_t)k;
    }
    return NULL;
}

// The add check (§3.2, §4): NULL, or why the line is refused. With `probe` (`cron add`) a script
// the line names must be one the runner may run, read and execute (permissions.md §3, §8.1): the
// same test the run makes, so that a mistake shows at once. A table's load asks without it: a file
// that isn't marked yet is no reason to set an entry aside, and the test that counts is the run's.
static const char *add_check(const char *what, char *why, size_t size, bool probe) {
    char text[SHELL_LINE_MAX + 1];
    if (strlen(what) > SHELL_LINE_MAX) {
        snprintf(why, size, "line over %d bytes", SHELL_LINE_MAX);
        return why;
    }
    snprintf(text, sizeof(text), "%s", what);
    words_t w;
    if (!words_split(text, &w)) {
        // A Lua task is the whole line, `lua [-p] [-m <size>] <file>` (#1137): not -e, and not lua
        // after a pipe (it reads one: `... | lua <file>`), whatever runs before. -p on a board
        // without PSRAM is refused when it starts (logged).
        if (w.v[0] && !strcmp(w.v[0], "lua")) {
            char path[SHELL_PATH_MAX], file[65];
            lua_opts_t o;
            const char *bad = lua_line(what, path, sizeof(path), &o, file, sizeof(file));
            if (bad) {
                snprintf(why, size, "%s", bad);
                return why;
            }
            const char *no = probe ? cron_port_may_run(path) : NULL;
            if (no) {
                snprintf(why, size, "%.64s: %s", file, no);
                return why;
            }
            return NULL;
        }
        for (int i = 1; i < w.n; i++)
            if (w.v[i] && w.kind[i - 1] == WORD_PIPE && !strcmp(w.v[i], "lua")) {
                snprintf(why, size, "%s", LUA_TASK_USE);
                return why;
            }
    }
    const char *bad = shell_sub_check_as(0, what, why, size);
    if (bad)
        return bad;
    snprintf(text, sizeof(text), "%s", what);
    if (words_split(text, &w) || !w.v[0])
        return "no command";
    for (int i = 0; i < w.n; i++) {
        if (!w.v[i] || (i && w.kind[i - 1] != WORD_PIPE) || strcmp(w.v[i], "sh"))
            continue;
        if (i + 1 >= w.n || !w.v[i + 1]) {
            snprintf(why, size, "sh needs a file");
            return why;
        }
        char path[SHELL_PATH_MAX];
        const char *no = !path_resolve("/", w.v[i + 1], path, sizeof(path)) ? "path too long"
                         : probe                                              ? cron_port_may_run(path)
                                                                              : NULL;
        if (no) {
            snprintf(why, size, "%.64s: %s", w.v[i + 1], no);
            return why;
        }
    }
    return NULL;
}

static void add(shell_t *sh, int argc, char **argv) {
    int dash = 2;
    while (dash < argc && strcmp(argv[dash], "--"))
        dash++;
    if (dash >= argc - 1 || dash == 2) {
        shell_eprintf(sh, "usage: cron add <schedule> [limit=<minutes>] -- <command line>\n");
        return;
    }
    char sched_text[96];
    size_t n = 0;
    for (int i = 2; i < dash; i++) {
        int k = snprintf(sched_text + n, sizeof(sched_text) - n, "%s%s", i > 2 ? " " : "",
                         argv[i]);
        if (k < 0 || (size_t)k >= sizeof(sched_text) - n) {
            shell_eprintf(sh, "cron: the schedule is too long\n");
            return;
        }
        n += (size_t)k;
    }
    cron_line_t l = {.limit = CRON_LIMIT_DEFAULT, .on = true};
    char why[128];
    const char *rest = cron_sched_parse(sched_text, &l.sched, why, sizeof(why));
    if (rest)
        rest = cron_limit_parse(rest, &l.limit, why, sizeof(why));
    if (rest && *rest) {
        snprintf(why, sizeof(why), "'%.32s': not part of a schedule (-- goes before the line)",
                 rest);
        rest = NULL;
    }
    if (!rest) {
        shell_eprintf(sh, "cron: %s\n", why);
        return;
    }
    char what[SHELL_LINE_MAX + 1];
    const char *bad = what_join(argv + dash + 1, argc - dash - 1, what, sizeof(what));
    if (!bad)
        bad = add_check(what, why, sizeof(why), true);
    if (bad) {
        shell_eprintf(sh, "cron: %s\n", bad);
        return;
    }
    // Not a deleted entry's number while its task still runs: the end and a crash name it.
    unsigned num = 0;
    for (unsigned i = 1; i <= CRON_MAX && !num; i++)
        if (!tab[i - 1].used && !(run && run->num == i))
            num = i;
    if (!num) {
        shell_eprintf(sh, "cron: the table is full (%d entries)\n", CRON_MAX);
        return;
    }
    l.num = num;
    l.what = what;
    if (!entry_set(&tab[num - 1], &l)) {
        shell_eprintf(sh, "cron: not enough memory\n");
        return;
    }
    if (!saved(sh)) {
        entry_clear(&tab[num - 1]);
        return;
    }
    char next[48];
    next_shown(&tab[num - 1], next, sizeof(next));
    shell_eprintf(sh, "cron: entry %u added: next run %s\n", num, next);
    // `at boot` and a reboot in the line: each boot's run would fail, a reboot being refused
    // so soon after boot (#769). Said, not refused: a word is all that is seen here.
    bool reboots = false;
    for (int i = dash + 1; i < argc && !reboots; i++)
        reboots = !strcmp(argv[i], "reboot");
    if (reboots && l.sched.kind == CRON_BOOT)
        shell_eprintf(sh, "cron: note: a scheduled task may reboot only after %u s up, so this "
                          "entry's reboot will be refused at each boot\n",
                      (unsigned)CRON_REBOOT_MIN_S);
    // What was added, as the entry's "started" line shows it: the schedule, and the start of the
    // line (cut, made printable by the log). The schedule first: it is short, the line is not.
    char when[64], shown[WHAT_SHOWN + 1];
    cron_sched_format(&tab[num - 1].sched, when, sizeof(when));
    what_shown(what, shown, sizeof(shown));
    shell_log_change(sh, "cron: entry %u added: %s '%s'", num, when, shown);
}

// cron del <n>: the entry, and the kept lines with its number (they would load as entry n
// once it is gone).
static void del(shell_t *sh, int argc, char **argv) {
    if (argc != 3) {
        shell_eprintf(sh, "usage: cron del <n>\n");
        return;
    }
    char *end;
    unsigned long n = strtoul(argv[2], &end, 10);
    if (*end || !*argv[2] || n < 1 || n > CRON_MAX) {
        shell_eprintf(sh, "cron: no entry %s\n", argv[2]);
        return;
    }
    // The kept lines without those numbered n.
    char *kept = NULL;
    size_t kept_len = 0;
    unsigned dropped = 0;
    if (st.kept_len) {
        kept = heap_alloc(HEAP_SHELL, st.kept_len + 1);
        if (!kept) {
            shell_eprintf(sh, "cron: not enough memory\n");
            return;
        }
        for (const char *k = st.kept; *k;) {
            const char *nl = strchr(k, '\n');
            size_t len = nl ? (size_t)(nl - k) + 1 : strlen(k);
            if (kept_num(k) == n)
                dropped++;
            else {
                memcpy(kept + kept_len, k, len);
                kept_len += len;
            }
            k += len;
        }
        kept[kept_len] = 0;
    }
    entry_t *e = &tab[n - 1];
    if (!e->used && !dropped) {
        if (kept)
            heap_release(HEAP_SHELL, kept);
        shell_eprintf(sh, "cron: no entry %s\n", argv[2]);
        return;
    }
    entry_t keep = *e;
    char *old_kept = st.kept;
    size_t old_len = st.kept_len;
    memset(e, 0, sizeof(*e));
    st.kept = kept;
    st.kept_len = kept_len;
    if (!saved(sh)) {
        *e = keep;
        st.kept = old_kept;
        st.kept_len = old_len;
        if (kept)
            heap_release(HEAP_SHELL, kept);
        return;
    }
    if (old_kept) {
        for (const char *k = old_kept; *k;) {
            const char *nl = strchr(k, '\n');
            size_t len = nl ? (size_t)(nl - k) : strlen(k);
            if (kept_num(k) == n)
                kept_log(k, len, "cron del");
            k += len + (nl ? 1 : 0);
        }
        heap_release(HEAP_SHELL, old_kept);
    }
    if (keep.what) {
        char when[64], shown[WHAT_SHOWN + 1];
        cron_sched_format(&keep.sched, when, sizeof(when));
        what_shown(keep.what, shown, sizeof(shown));
        shell_log_change(sh, "cron: entry %lu deleted: %s '%s'", n, when, shown);
        heap_release(HEAP_SHELL, keep.what);
    } else {
        shell_log_change(sh, "cron: entry %lu deleted", n);
    }
    queue_drop((unsigned)n);
    if (st.asked == n)
        st.asked = 0;
    char also[64] = "";
    if (dropped)
        snprintf(also, sizeof(also), "%s%u line%s numbered %lu that didn't load",
                 keep.used ? ", and " : "", dropped, dropped == 1 ? "" : "s", n);
    if (keep.used)
        shell_eprintf(sh, "cron: entry %lu deleted%s%s\n", n, also,
                      run && run->num == n ? " (its running task finishes)" : "");
    else
        shell_eprintf(sh, "cron: deleted %s\n", also);
}

static void cron_command(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : NULL;
    if (!sub) {
        list(sh);
        return;
    }
    if (!strcmp(sub, "status")) {
        status(sh);
        return;
    }
    if (!strcmp(sub, "stop")) {
        if (run && sh == &run->sh) {        // a task's own line: its runner is in use
            shell_eprintf(sh, "cron: a task can't stop itself\n");
            shell_job_failed(sh);
            return;
        }
        if (!run && st.asked) {
            shell_eprintf(sh, "cron: entry %u won't run: it hadn't started\n", st.asked);
            st.asked = 0;
            return;
        }
        if (!run) {
            shell_eprintf(sh, "cron: no task is running\n");
            return;
        }
        char why[64];
        unsigned n = run->num;
        snprintf(why, sizeof(why), "cron stop from %s", cron_port_session(sh));
        task_stop(why);
        shell_eprintf(sh, "cron: entry %u %s\n", n, run ? "stopping" : "stopped");
        return;
    }
    bool known = !strcmp(sub, "add") || !strcmp(sub, "del") || !strcmp(sub, "run") ||
                 !strcmp(sub, "enable") || !strcmp(sub, "disable") || !strcmp(sub, "on") ||
                 !strcmp(sub, "off");
    if (!known) {
        shell_eprintf(sh, "usage: cron [status | stop | add | del | run | enable | disable | "
                          "on | off]  (man cron)\n");
        return;
    }
    if (!shell_require_root(sh))
        return;
    if (!strcmp(sub, "add")) {
        add(sh, argc, argv);
        return;
    }
    if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
        bool off = !strcmp(sub, "off");
        bool stop = argc == 3 && off && !strcmp(argv[2], "--stop");
        if (argc > 3 || (argc == 3 && !stop)) {
            shell_eprintf(sh, "usage: cron on | off [--stop]\n");
            return;
        }
        if (!cron_port_set_off(off)) {
            shell_eprintf(sh, "cron: the setting couldn't be saved\n");
            return;
        }
        shell_log_change(sh, "cron: %s", off ? "off" : "on");
        if (stop && run)
            task_stop("cron off --stop");
        shell_eprintf(sh, "cron: %s%s\n", off ? "off" : "on",
                      !off || !run ? ""
                      : stop       ? " (the running task is stopping)"
                                   : " (the running task finishes: cron off --stop ends it)");
        return;
    }
    if (!strcmp(sub, "del")) {
        del(sh, argc, argv);
        return;
    }
    unsigned n = entry_arg(sh, argc, argv);
    if (!n)
        return;
    entry_t *e = &tab[n - 1];
    if (!strcmp(sub, "run")) {
        if (run) {
            shell_eprintf(sh, "cron: entry %u is running: one task at a time\n", run->num);
            return;
        }
        if (st.asked) {
            shell_eprintf(sh, "cron: entry %u is queued to run: one task at a time\n", st.asked);
            return;
        }
        // Started by the next cron_poll(), a moment later: a task's command runs at the main
        // loop's depth, not under this line's (a script's, a pipeline's).
        st.asked = (uint8_t)n;
        shell_log_change(sh, "cron: entry %u run asked", n);
        shell_eprintf(sh, "cron: entry %u queued: it starts in a moment (the log says when, and "
                          "has its output)\n", n);
        return;
    }
    bool on = !strcmp(sub, "enable");
    if (e->on == on) {
        shell_eprintf(sh, "cron: entry %u is already %s\n", n, on ? "enabled" : "disabled");
        return;
    }
    e->on = on;
    if (!saved(sh)) {
        e->on = !on;
        return;
    }
    shell_log_change(sh, "cron: entry %u %s", n, on ? "enabled" : "disabled");
    shell_eprintf(sh, "cron: entry %u %s\n", n, on ? "enabled" : "disabled");
}

static const shell_word_t cron_words[] = {
    {"status", NULL, 0}, {"stop", NULL, 0},     {"add", NULL, SHELL_ROOT},
    {"del", NULL, SHELL_ROOT}, {"run", NULL, SHELL_ROOT}, {"enable", NULL, SHELL_ROOT},
    {"disable", NULL, SHELL_ROOT}, {"on", NULL, SHELL_ROOT}, {"off", NULL, SHELL_ROOT},
    {NULL, NULL, 0},
};

const shell_cmd_t cron_commands[] = {
    {"cron", NULL, cron_command, cron_words, 0},
    {0},
};
