// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Scheduled tasks (cron.h, docs/design/cron.md).

#include "cron/cron.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "cron/cron_port.h"
#include "cron/cron_sched.h"
#include "files/path.h"
#include "shell/byname.h"
#include "core/utf8cut.h"
#include "shell/termtext.h"
#include "shell/words.h"

#define CRON_TAB_MAX (CRON_MAX * (SHELL_LINE_MAX + 48))     // the file's longest
#define CRON_RETRY_US 10000000u     // a table that couldn't be read is read again after this,
#define CRON_RETRY_TIMES 50u        // or this many times what the try took: a failing card may hold
                                    // the main loop for some seconds at each
#define CRON_LOG_PER_SEC 10         // output lines a second, as sos.log's (script_host.c)
#define CRON_OUT_MAX 120            // a log line of output, after "cron 16: "
#define MARKER_MAGIC 0xC7A50000u    // scratch 5 while a task runs: this | line hash << 8 | number
#define MARKER_MASK 0xFFFF0000u
#define MOUNT_RETRY_US 60000000u    // a card that is in and can't be mounted
#define CORE1_RETRY_US 100000u      // a program that was stopped is gone after about this
#define CRON_LUA_GRACE_S 30        // a Lua task asked to stop has this long, then is let go
#define WHAT_SHOWN 60               // the longest part of a task's line in a log message
#define TAB_PATH "/var/conf/cron.tab"
#define TAB_PART TAB_PATH ".part"
#define TAB_OLD TAB_PATH ".old"

typedef enum { LAST_NONE, LAST_OK, LAST_FAILED, LAST_STOPPED, LAST_REFUSED } last_t;

static const char *const last_names[] = {"", "ok", "failed", "stopped", "refused"};

// What an entry's owner is told in their own list about a run that didn't happen (§8.1): a user
// can't read the board's log, where each of these is also said. Kept in RAM, until the entry's
// next run starts.
typedef enum {
    NOTE_NONE,
    NOTE_CRASH,                     // switched off: it was running at a crash
    NOTE_STILL_RUNNING,             // came due again while it still ran: skipped
    NOTE_STILL_WAITING,             // came due again while it still waited: skipped
    NOTE_CRON_OFF,                  // came due while cron was off: skipped
    NOTE_NO_CRED,                   // refused: the user has no credential record
    NOTE_NO_MEMORY,                 // refused: not enough memory
    NOTE_NO_START,                  // refused: its Lua script didn't start
    NOTE_OTHERS,                    // refused: root's, and someone else can change what it runs
    NOTE_CORE1,                     // its program had no core 1 to run on: skipped
    NOTE_PROGRAM,                   // refused: a command in it is a program now
    NOTE_USER_LOG,                  // its output couldn't be written to cron.log
} note_t;

static const char *const note_texts[] = {
    "",
    "switched off: it was running when the board crashed ('cron enable <n>' puts it back)",
    "skipped: it came due again while it was still running",
    "skipped: it came due again while it was still waiting for its turn",
    "skipped: cron was off ('cron on' is root's)",
    "refused: no credential record for the user: the board needs a restart",
    "refused: not enough memory",
    "refused: its Lua script didn't start (the log says why)",
    "refused: someone other than root could change what it runs (the log says which file)",
    "skipped: another program or script was running on core 1 ('ps')",
    "refused: a command in it is a program now: once that is installed, add the entry again",
    "its output couldn't be written to cron.log in the home",
};

typedef struct {
    bool used;
    bool on;
    cron_sched_t sched;
    uint16_t uid;                   // whose: 0 root's, else a user's (docs/design/permissions.md §8.1)
    uint16_t limit;                 // minutes
    char *what;                     // HEAP_SHELL, its own length
    uint8_t last;                   // last_t: the last run since boot
    int64_t last_at;                // its start, UTC (0: none)
    uint32_t last_secs;
    bool off_said;                  // "skipped: cron is off" logged in this off period
    bool wait_said;                 // "due again, still waiting" logged since it started waiting
    uint8_t note;                   // note_t: what its owner's list says of the run that wasn't
} entry_t;

typedef struct {
    shell_t sh;                     // the runner: bound to cron_io, console = false
    shell_sub_t sub;                // the entry's line, an inner line (#685)
    char what[SHELL_LINE_MAX + 1];  // the line, for messages (sub.line is split into words)
    uint16_t uid;                   // whose entry it is, and so whose the runner shell is
    char user[SHELL_USER_MAX + 1];  // that user's name ("root" for 0)
    const fs_cred_t *cred;          // a user's: what writes their cron.log (NULL for root's)
    char home[SHELL_PATH_MAX];      //   and where it is
    bool log_failed;                //   a line of it didn't get there (said once a run)
    bool lua;                       // a Lua task (`lua <file>`): no shell, a script on core 1
    uint32_t lua_handle;            // cron_port_lua_start()'s
    uint64_t stop_us;               // when a Lua task was asked to stop
    bool others;                    // cron_refuses() refused a file of this run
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
    uint64_t unread_us;             //   (retried after retry_us; nothing saved till then)
    uint64_t retry_us;              // CRON_RETRY_US or more (table_load())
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
    bool no_card;                   // this poll found no card in the socket (table_follow())
    uint64_t mount_us;              // a card is in, but couldn't be mounted: when to try again; 0: no
    uint8_t asked;                  // `cron run`'s entry: started by the next cron_poll(), at the
                                    //   main loop's depth rather than under the typed line
    uint32_t refused_card;          // the card not adopted that the log has said so for
    unsigned dropped_users;         // lines the last load dropped for a user who is none now
    uint32_t turn_seq;              // counts the starts of users' tasks
    struct {
        uint16_t uid;
        uint32_t seq;               // turn_seq at the user's last start; 0 free
    } turns[CRON_MAX];              // when each user last had a turn (§8.1)
} st = {.minute = -1};

static const char *add_check(const char *what, char *why, size_t size, bool probe, uint16_t uid,
                             const char *cwd);
static bool others_can_change(const entry_t *e, char *said, size_t size);
static void turn_taken(uint16_t uid);

// An entry's time limit: a user's is the default at most (§8.1), root's as it was written.
static unsigned entry_limit(const entry_t *e) {
    return e->uid && e->limit > CRON_LIMIT_DEFAULT ? CRON_LIMIT_DEFAULT : e->limit;
}

// Is entry e the caller's to see and change: root's every entry, a user's their own.
static bool mine(const shell_t *sh, const entry_t *e) {
    return shell_is_root(sh) || (sh && sh->io && shell_uid(sh) == e->uid);
}

// Is the task that runs the caller's: by the user it was started for. Its entry may be deleted by
// now, or be another card's.
static bool run_mine(const shell_t *sh) {
    return run && (shell_is_root(sh) || (sh && sh->io && shell_uid(sh) == run->uid));
}

// --- the user's own notices and log (§8.1) ------------------------------------------------------

// A user's line in the cron.log of their home, as them. NULL, or why not.
static const char *user_log(const fs_cred_t *cred, const char *home, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static const char *user_log(const fs_cred_t *cred, const char *home, const char *fmt, ...) {
    char line[CRON_OUT_MAX + 48];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    return cron_port_user_log(cred, home, line);
}

// What the owner's list says of entry n: a note, if there is one.
// Does the line have a command that is no longer in the firmware (byname_ported())? Then the first such in `name`, and what to say of
// it in `said`. Such an entry stays in the table, and each run is refused: a name there doesn't come to mean a file (run-by-name.md
// §5), and its owner sees it in their list. Its own frame, as put_paths().
#define GONE_NAME 16
#define GONE_SAID 128
static __attribute__((noinline)) bool gone_command(const char *what, char name[GONE_NAME], char said[GONE_SAID]) {
    const char *package = shell_line_unknown_words(what, name, GONE_NAME) ? byname_ported(name) : NULL;
    if (!package)
        return false;
    if (SOS_HAVE_NATIVE)
        snprintf(said, GONE_SAID, "%s is a program now: once its package, %s, is installed, add the entry again", name, package);
    else
        snprintf(said, GONE_SAID, "%s: unknown command (%s)", name, byname_left_out(name));
    return true;
}

static void note_set(entry_t *e, note_t note) {
    e->note = (uint8_t)note;
}

static void note_shown(shell_t *sh, unsigned n, const entry_t *e, const char *lead) {
    if (!e->note)
        return;
    const char *t = note_texts[e->note];
    char text[160];
    char num[8];
    snprintf(num, sizeof(num), "%u", n);
    size_t k = 0;
    for (; *t && k + 3 < sizeof(text); t++) {      // the "<n>" of the text is this entry's
        if (!strncmp(t, "<n>", 3)) {
            k += (size_t)snprintf(text + k, sizeof(text) - k, "%s", num);
            t += 2;
        } else
            text[k++] = *t;
    }
    text[k] = 0;
    shell_printf(sh, "%s%s\n", lead, text);
}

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
        snprintf(buf, size, "%.*s...", (int)utf8_cut(what, n, WHAT_SHOWN - 3), what);
    termtext_line(buf, size - 1, buf);      // root reads others'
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
    e->uid = l->uid;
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

// A kept line's bytes for a person to read, up to size - 1: control bytes, a NUL too, as '.'.
static const char *kept_text(const char *line, size_t len, char *buf, size_t size) {
    size_t n = len < size - 1 ? len : size - 1;
    for (size_t i = 0; i < n; i++)
        buf[i] = (unsigned char)line[i] < 0x20 || line[i] == 0x7f ? '.' : line[i];
    buf[n] = 0;
    return buf;
}

// A kept line into the log as it is (in pieces, past a log line's length), as it is dropped.
static void kept_log(const char *line, size_t len, const char *why) {
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: a line that didn't load dropped from "
            "/var/conf/cron.tab (%s); it was:", why);
    for (size_t at = 0; at < len || !at; at += CRON_OUT_MAX) {
        char text[CRON_OUT_MAX + 1];
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron:   %s",
                kept_text(line + at, len - at, text, sizeof(text)));
        if (!len)
            break;
    }
}

// The kept lines go by their length, not as a string: one may hold a NUL byte. The length of the
// line at k, without its '\n' (each has one).
static size_t kept_line(const char *k) {
    const char *nl = memchr(k, '\n', st.kept_len - (size_t)(k - st.kept));
    return (size_t)(nl - k);
}

// for each kept line k
#define EACH_KEPT_K \
    for (const char *k = st.kept; k && k < st.kept + st.kept_len; k += kept_line(k) + 1)

static void kept_drop_all(const char *why) {
    EACH_KEPT_K
        kept_log(k, kept_line(k), why);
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
// after st.retry_us: until then nothing is saved, or the next save would write the empty
// table over the file (#770). Said in the log once, and when a later read works.
// `sd adopt` is reading the table to remove the users' entries (cron_switch_all_off()): their
// lines load for that, where on a card that isn't adopted they are kept unread, so that a user
// with the same number can't see or change them (§6, §8.1).
static bool adopting;

static void table_load(void) {
    for (int i = 0; i < CRON_MAX; i++)
        entry_clear(&tab[i]);
    kept_clear();
    st.dropped_users = 0;
    st.queued = 0;                  // numbers of the table before: not this one's entries
    st.asked = 0;
    bool retry = st.unread != NULL;
    st.unread_us = shell_now_us();
    // DMA target: fs_read's buffer (psram.md §3.2)
    char *buf = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, CRON_TAB_MAX + 1);
    const char *why = "not enough memory";
    int len = buf ? tab_read(buf, CRON_TAB_MAX, &why) : -1;
    uint64_t took = shell_now_us() - st.unread_us;
    st.retry_us = took * CRON_RETRY_TIMES > CRON_RETRY_US ? took * CRON_RETRY_TIMES : CRON_RETRY_US;
    if (len < 0) {
        if (buf)
            heap_release(HEAP_SHELL, buf);
        if (!why)
            why = "can't be read";
        if (!retry)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: /var/conf/cron.tab: %s; no entries "
                    "until it can be read (tried again every %u s; nothing is saved till then)",
                    why, (unsigned)(st.retry_us / 1000000u));
        st.unread = why;
        return;
    }
    buf[len] = 0;
    // Lines that don't load are moved to the start of buf (never past where the reading is), to
    // be kept as they are.
    size_t kept = 0;
    unsigned lineno = 0, loaded = 0;
    bool short_of_memory = false;   // an entry that didn't load for memory alone
    for (char *line = buf; line < buf + len;) {
        char *end = memchr(line, '\n', (size_t)(buf + len - line));
        size_t n = (size_t)((end ? end : buf + len) - line);
        line[n] = 0;
        lineno++;
        if (n && line[n - 1] == '\r')
            line[--n] = 0;
        if (n) {
            cron_line_t l;
            char bad[128], who[SHELL_USER_MAX + 1];
            const char *no = NULL;
            bool gone = false;          // an entry of a user who is none now: dropped (§8.1)
            if (strlen(line) != n)
                no = "it has a NUL byte";
            else if (!cron_line_parse(line, &l, bad, sizeof(bad)))
                no = bad;
            else if (strlen(l.what) > SHELL_LINE_MAX)
                no = "the command line is too long";
            else if (tab[l.num - 1].used)
                no = snprintf(bad, sizeof(bad), "entry %u twice", l.num) > 0 ? bad : "twice";
            else if (l.uid && !adopting && !cron_port_card_adopted())
                no = "a user's entry on a card that isn't adopted ('sd adopt')";
            else if (l.uid && !cron_port_user(l.uid, who, sizeof(who)))
                gone = true;
            else
                no = add_check(l.what, bad, sizeof(bad), false, l.uid, "/");
            if (gone) {
                st.dropped_users++;
                if (!(retry && st.lines_said))
                    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                            "cron: /var/conf/cron.tab:%u: entry %u dropped: user %u is no user "
                            "now", lineno, l.num, (unsigned)l.uid);
            } else if (!no && !entry_set(&tab[l.num - 1], &l)) {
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
            } else if (!gone) {
                char name[GONE_NAME], said[GONE_SAID];
                if (!(retry && st.lines_said) && gone_command(l.what, name, said))
                    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u won't run: %s", l.num, said);
                loaded++;
            }
        }
        if (!end)
            break;
        line = end + 1;
    }
    // A good entry short of memory would not run till the next load, and the lines not loaded
    // that can't be kept would be dropped by the next save: either way the table counts as
    // unread, read again after st.retry_us with nothing saved till then (#889). Its entries go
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
                    partial, (unsigned)(st.retry_us / 1000000u));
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
                         .uid = e->uid, .on = e->on, .what = e->what};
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

// The lines the rate limit still lets through this second; all of them once it is over, whether or
// not anything was written since (log_quota_take() starts the next).
static unsigned quota_left(const log_quota_t *q) {
    if (shell_now_us() - q->window_us >= 1000000u)
        return CRON_LOG_PER_SEC;
    return q->count < CRON_LOG_PER_SEC ? CRON_LOG_PER_SEC - q->count : 0;
}

// A line of a user's task's output goes to the cron.log of their home, as them; the board's log
// has no word of it (§8.1). If the file can't be written that is said once a run, in the log and
// in their list, and the lines go nowhere.
static void user_out(runner_t *r, const char *text) {
    char line[CRON_OUT_MAX + 48];
    snprintf(line, sizeof(line), "cron %u: %s", r->num, text);
    const char *why = cron_port_user_log(r->cred, r->home, line);
    if (why && !r->log_failed) {
        r->log_failed = true;
        entry_t *e = &tab[r->num - 1];
        if (e->used)
            note_set(e, NOTE_USER_LOG);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u of %s: its output can't go to "
                "%s/" CRON_USER_LOG ": %s", r->num, r->user, r->home, why);
    }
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
        if (r->uid) {
            char n[48];
            snprintf(n, sizeof(n), "... (%u line%s not written)", r->dropped,
                     r->dropped == 1 ? "" : "s");
            user_out(r, n);
        } else
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron %u: ... (%u line%s not logged)", r->num,
                    r->dropped, r->dropped == 1 ? "" : "s");
        r->dropped = 0;
    }
    if (r->uid)
        user_out(r, r->out);
    else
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

// Room for one message of up to CRON_SPACE bytes while the rate limit has the log lines it may
// take, one more if a line is begun; else none, so that commands that pace themselves wait (as for
// a slow terminal) instead of losing its end. No more than a few lines: cat fills the room it is
// offered. Lines past the second's quota are still lost from a longer message, or from many short
// lines written at once.
#define CRON_SPACE_LINES 4
#define CRON_SPACE (CRON_SPACE_LINES * CRON_OUT_MAX)
_Static_assert(CRON_SPACE_LINES + 1 <= CRON_LOG_PER_SEC, "a new second must give room");

static int cron_space(void *ctx) {
    runner_t *r = ctx;
    if (quota_left(&r->quota) < CRON_SPACE_LINES + (r->out_len ? 1u : 0u))
        return 0;
    return CRON_SPACE;
}

static int cron_columns(void *ctx) {
    (void)ctx;
    return -1;
}

// What the record of a change a task makes says after the user: "root (scheduled entry 3)"
// (docs/design/permissions.md §8.1).
static void cron_identity(const shell_t *sh, char *out, size_t len) {
    const runner_t *r = sh->ctx;
    snprintf(out, len, "(scheduled entry %u)", r->num);
}

static const shell_io_t cron_io = {
    .name = "cron",
    .read = cron_read,
    .write = cron_write,
    .logout = NULL,
    .crlf = false,
    .console = false,
    .write_space = cron_space,
    .space_max = CRON_SPACE,        // less than cp and others ask for: they go on at this (#1377)
    .columns = cron_columns,
    .identity = cron_identity,
    .unattended = true,
};

// --- running a task ----------------------------------------------------------------------------

bool cron_is_runner(const shell_t *sh) {
    return sh && sh->io == &cron_io;
}

bool cron_restart_allowed(shell_t *sh, const char *what) {
    if (shell_is_root(sh))              // a root entry's runner is root's (§8.1)
        return true;
    shell_refuse_root(sh, what);
    return false;
}

bool cron_reboot_refused(const shell_t *sh, unsigned *up_s) {
    uint64_t up = shell_now_us() / 1000000;
    *up_s = up > UINT32_MAX ? UINT32_MAX : (unsigned)up;
    return cron_is_runner(sh) && up < CRON_REBOOT_MIN_S;
}

#define OTHERS_SAID 240
#define OTHERS_PATH 90u

// Why root's schedule doesn't run `path`, and what to do; `at` is cron_port_untrusted()'s. Never to take a directory
// from whoever has it: it may be their home.
// Within what a line of the terminal takes (shell_printf()): a long path loses its start.
static void others_say(char *out, size_t size, const char *path, const char *why, const char *at) {
    const char *to_do = strcmp(path, at) ? "Move it to a directory of root's, as /root" : "First 'chown root' and 'chmod go-w' it";
    size_t n = strlen(path), left = n + strlen(why) + strlen(at) + strlen(to_do) + 42;
    const bool named = at[0] && strcmp(path, at) && left < size;      // which directory, if there is room
    snprintf(out, size, "%s%s %s%s%s%s: root's schedule doesn't run it. %s", n > OTHERS_PATH ? "..." : "",
             n > OTHERS_PATH ? path + n - OTHERS_PATH : path, why, named ? " (" : "", named ? at : "", named ? ")" : "", to_do);
}

// The running task, root's, was about to run the file at `path`: true if others can change it, which the log then says.
static __attribute__((noinline)) bool refused_for_others(const char *path) {
    const char *why = cron_port_untrusted(0, path, NULL, 0);
    if (!why)
        return false;
    if (!run->others) {                 // three lines: one of the log has 160 bytes
        const unsigned n = run->num;
        const size_t len = strlen(path);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u refused: %s%s", n, len > OTHERS_PATH ? "..." : "",
                len > OTHERS_PATH ? path + len - OTHERS_PATH : path);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u: it %s", n, why);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u: 'cron' says what to do", n);
    }
    run->others = true;
    return true;
}

bool cron_refuses(const shell_t *sh, const char *path) {
    return cron_is_runner(sh) && shell_is_root(sh) && run && refused_for_others(path);
}

// The FNV-1a hash of entry n's line.
static uint32_t line_hash(unsigned n) {
    uint32_t h = 2166136261u;
    for (const char *c = tab[n - 1].what ? tab[n - 1].what : ""; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    return h;
}

// The crash marker of entry n: the magic, 8 bits of its line's hash and its number.
static uint32_t marker_of(unsigned n) {
    uint32_t h = line_hash(n);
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
        if (r->uid) {
            char n[48];
            snprintf(n, sizeof(n), "... (%u line%s not written)", r->dropped,
                     r->dropped == 1 ? "" : "s");
            user_out(r, n);
        } else
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron %u: ... (%u line%s not logged)", r->num,
                    r->dropped, r->dropped == 1 ? "" : "s");
        r->dropped = 0;
    }
    uint32_t secs = (uint32_t)((shell_now_us() - r->start_us) / 1000000u);
    if (r->stop[0])
        last = LAST_STOPPED;
    else if (r->others)
        last = LAST_REFUSED, how = "";
    char shown[WHAT_SHOWN + 1];
    what_shown(r->what, shown, sizeof(shown));
    char of[SHELL_USER_MAX + 8] = "";
    if (r->uid)
        snprintf(of, sizeof(of), " of %s", r->user);
    log_msg(SOS_LOG_DAEMON | (last == LAST_OK ? SOS_LOG_NOTICE : SOS_LOG_WARNING),
            "cron: entry %u%s '%s' ended: %s%s%s%s after %lu s", r->num, of, shown,
            last_names[last], r->stop[0] ? " (" : "", r->stop, r->stop[0] ? ")" : how,
            (unsigned long)secs);
    entry_t *e = &tab[r->num - 1];
    if (e->used) {
        e->last = (uint8_t)last;
        e->last_at = r->start_at;
        e->last_secs = secs;
        if (r->others)
            note_set(e, NOTE_OTHERS);
    }
    runner_free();
}

static void task_end(shell_sub_result_t res) {
    task_finish(res == SHELL_SUB_DONE ? LAST_OK : LAST_FAILED,
                res == SHELL_SUB_ASKED    ? " (it asks a question)"
                : res == SHELL_SUB_SCREEN ? " (it needs the screen)"
                                          : "");
}

// The path of the file a task's line names, w->v[at], from `cwd`, the home of the entry's user ("/":
// they have none). A bare ~ is that home, as it is when the line runs. NULL, or why not.
#define NO_HOME "~: the entry's user has no home directory"
static const char *task_path(const char *cwd, const words_t *w, int at, char *path, size_t size) {
    const char *file = w->v[at];
    if (w->kind[at] & WORD_HOME) {
        if (!strcmp(cwd, "/"))
            return NO_HOME;
        file += 1 + strspn(file + 1, "/");      // what follows it, from there
        if (!*file)
            file = ".";
    }
    return path_resolve(cwd, file, path, size) ? NULL : "path too long";
}

#define LUA_TASK_USE "a Lua task is 'lua " SCRIPT_OPTS_USE " <file>', nothing else"

// `lua [-p | -s] [-m <size>] [-f] <file>` (the options as the lua command takes them, script_opts.h): NULL with
// the options in *o and the file's path, resolved from cwd, in path, and the file as typed in
// file[] (for messages; may be NULL). `cwd` is where a relative path starts (the entry's user's
// home, §8.1). Otherwise why it isn't a Lua task: LUA_TASK_USE, or what is
// wrong with an option ("-m: the size must be from 16K to 8M").
static const char *lua_line(const char *what, const char *cwd, char *path, size_t size,
                            script_opts_t *o, char *file, size_t file_cap) {
    char text[SHELL_LINE_MAX + 1];
    snprintf(text, sizeof(text), "%s", what);
    words_t w;
    if (words_split(text, &w) || w.n < 2 || !w.v[0] || strcmp(w.v[0], "lua"))
        return LUA_TASK_USE;
    for (int i = 0; i < w.n; i++)               // words only: an operator (|, >) is a NULL word
        if (!w.v[i])
            return LUA_TASK_USE;
    int at = 1;
    const char *bad = script_opts_take(w.n, w.v, &at, o);
    if (bad)
        return bad;
    if (at != w.n - 1 || w.v[at][0] == '-')     // one file, after the options, and nothing else
        return LUA_TASK_USE;
    if (file)
        snprintf(file, file_cap, "%s", w.v[at]);
    bad = task_path(cwd, &w, at, path, size);
    return bad && strcmp(bad, NO_HOME) ? LUA_TASK_USE : bad;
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
    // The entry's user must be a user now, tested each time one starts (§8.1): a card can be away
    // when a user is removed. The entry goes, and is said.
    char user[SHELL_USER_MAX + 1];
    if (!cron_port_user(e->uid, user, sizeof(user))) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u '%s' dropped: user %u is no "
                "user now", n, shown, (unsigned)e->uid);
        entry_clear(e);
        const char *why = table_save();
        if (why)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: not saved: %s", why);
        return;
    }
    // Its credential, which the run's own files are opened with. None (the credential table is
    // full, §8): refused and logged, never "nobody"'s.
    const fs_cred_t *cred = cron_port_cred(e->uid);
    if (!cred) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u '%s' refused: no credential "
                "record for %s: the board needs a restart", n, shown, user);
        e->last = LAST_REFUSED;
        e->last_at = cron_port_now();
        e->last_secs = 0;
        note_set(e, NOTE_NO_CRED);
        return;
    }
    char home[SHELL_PATH_MAX];
    cron_port_home(e->uid, user, home, sizeof(home));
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
        note_set(e, NOTE_NO_MEMORY);
        if (e->uid)
            user_log(cred, home, "cron %u: refused: not enough memory", n);
        return;
    }
    run = r;
    note_set(e, NOTE_NONE);                 // this run is the news now
    e->wait_said = false;
    if (e->uid) {                           // their turn is taken, and their output has a place
        r->cred = cred;
        snprintf(r->home, sizeof(r->home), "%s", home);
        turn_taken(e->uid);
    }
    r->num = n;
    r->uid = e->uid;
    snprintf(r->user, sizeof(r->user), "%s", user);
    r->limit = entry_limit(e);
    snprintf(r->what, sizeof(r->what), "%s", e->what);
    r->start_us = shell_now_us();
    r->start_at = cron_port_now();
    char of[SHELL_USER_MAX + 8] = "";
    if (e->uid)
        snprintf(of, sizeof(of), " of %s", user);
    char path[SHELL_PATH_MAX];
    script_opts_t o;
    if (!lua_line(r->what, home, path, sizeof(path), &o, NULL, 0)) {
        r->lua = true;
        char tag[16];
        snprintf(tag, sizeof(tag), "cron %u", n);
        if (!e->uid && refused_for_others(path)) {      // and core 0 asks again at each open (held.alone)
            task_finish(LAST_REFUSED, "");
            return;
        }
        const char *why = cron_port_lua_start(path, tag, &o, e->uid, user, &r->lua_handle);
        if (why) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u%s '%s' refused: %s", n, of,
                    shown, why);
            e->last = LAST_REFUSED;
            e->last_at = r->start_at;
            e->last_secs = 0;
            note_set(e, NOTE_NO_START);
            if (e->uid)
                user_log(cred, home, "cron %u: refused: %s", n, why);
            runner_free();
            return;
        }
        cron_port_set_marker(marker_of(n));
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron: entry %u%s '%s' started", n, of, shown);
        return;
    }
    char name[GONE_NAME], said[GONE_SAID];
    if (gone_command(r->what, name, said)) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "cron: entry %u%s '%s' refused: %s", n, of, shown, said);
        e->last = LAST_REFUSED;
        e->last_at = r->start_at;
        e->last_secs = 0;
        note_set(e, NOTE_PROGRAM);
        if (e->uid)
            user_log(cred, home, "cron %u: refused: %s", n, said);
        runner_free();
        return;
    }
    shell_bind(&r->sh, &cron_io, r);
    // The entry's user (shell_bind() alone makes it "nobody"): their commands and files, from
    // their home (§8.1). Root's entry is root's: what root may type over SSH, not the console's.
    shell_set_user(&r->sh, e->uid, user);
    snprintf(r->sh.cwd, sizeof(r->sh.cwd), "%s", home);
    cron_port_set_marker(marker_of(n));
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "cron: entry %u%s '%s' started", n, of, shown);
    r->sub.goes_on = true;                  // `a; b` as cron's sh: b runs after a failure too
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
                    "cron: entry %u didn't stop within %d s: Lua is still running it ('ps', 'kill')", run->num, CRON_LUA_GRACE_S);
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
    note_set(e, NOTE_CRON_OFF);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "cron: entry %u skipped: cron is off (said once until cron is on again)", n);
}

// Entry n is due in this tick: it waits for its turn (§8.1). One task runs at a time, so an entry
// that comes due while one runs is queued, not skipped (one user's task every minute would
// otherwise make root's entries skip); queue_start() says whose turn is next. It is skipped, once
// and said, only if it is itself the task that runs, or already waits.
static void due(unsigned n) {
    entry_t *e = &tab[n - 1];
    if (cron_port_off()) {
        off_skip(n);
        return;
    }
    for (unsigned i = 0; i < st.queued; i++)
        if (st.queue[i] == n) {
            if (run && !e->wait_said) {     // an earlier tick's turn is still to come
                e->wait_said = true;
                log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                        "cron: entry %u skipped: it came due again while it still waits for its "
                        "turn (said once)", n);
                note_set(e, NOTE_STILL_WAITING);
            }
            return;
        }
    if (run && run->num == n) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: entry %u skipped: it is still running", n);
        note_set(e, NOTE_STILL_RUNNING);
        return;
    }
    st.queue[st.queued++] = (uint8_t)n;     // at most once each: CRON_MAX places
}

static void queue_drop(unsigned n) {
    unsigned k = 0;
    for (unsigned i = 0; i < st.queued; i++)
        if (st.queue[i] != n)
            st.queue[k++] = st.queue[i];
    st.queued = k;
}

// When uid last had a turn (turn_seq at its start; 0: not since boot), and the start of one.
static uint32_t turn_of(uint16_t uid) {
    for (int i = 0; i < CRON_MAX; i++)
        if (st.turns[i].seq && st.turns[i].uid == uid)
            return st.turns[i].seq;
    return 0;
}

static void turn_taken(uint16_t uid) {
    int at = -1;
    for (int i = 0; i < CRON_MAX && at < 0; i++)
        if (st.turns[i].seq && st.turns[i].uid == uid)
            at = i;
    for (int i = 0; i < CRON_MAX && at < 0; i++)
        if (!st.turns[i].seq)
            at = i;
    if (at < 0) {                   // none free: the one who ran longest ago goes (a user not
        at = 0;                     // there is first in turn, as that one would be)
        for (int i = 1; i < CRON_MAX; i++)
            if (st.turns[i].seq < st.turns[at].seq)
                at = i;
    }
    st.turns[at].uid = uid;
    st.turns[at].seq = ++st.turn_seq;
}

// Whose turn it is: root's entries first, in the order they came due; then one for each user in
// turn, the user who ran longest ago first (a user with two waiting has the earlier one first).
static unsigned queue_next(void) {
    unsigned best = 0;
    uint32_t best_key = 0;
    for (unsigned i = 0; i < st.queued; i++) {
        const entry_t *e = &tab[st.queue[i] - 1];
        uint32_t key = e->used && e->uid ? turn_of(e->uid) + 1 : 0;
        if (i == 0 || key < best_key) {
            best = i;
            best_key = key;
        }
    }
    return st.queue[best];
}

// Does the line start a compiled program itself (`native <file>`, first or after a `|`)?
static __attribute__((noinline)) bool line_of_program(const char *what) {
    char text[SHELL_LINE_MAX + 1];
    words_t w;
    for (size_t at = 0; words_next_part(what, &at, text, sizeof(text));) {
        if (words_split(text, &w))
            return false;
        for (int i = 0; i < w.n; i++)
            if (w.v[i] && (!i || w.kind[i - 1] == WORD_PIPE) && !strcmp(w.v[i], "native"))
                return true;
    }
    return false;
}

// A program stopped a moment ago (an entry's, at its limit) still has core 1. Any line may need it, a Lua task or a
// script's line as well: whoever is next waits for that, and isn't refused for it.
static bool core1_ending(void) {
    if (cron_port_core1() != CRON_CORE1_ENDING)
        return false;
    loop_due(shell_now_us() + CORE1_RETRY_US);
    return true;
}

// Reads the table of the card that is mounted. What waits keeps its turn if that table has it with the same line,
// for the same user, and on; the rest is dropped, and logged.
static void table_reload(uint32_t card) {
    st.mount_us = 0;
    struct { uint32_t line; uint16_t uid; } was[CRON_MAX];
    uint8_t queue[CRON_MAX];
    const unsigned queued = st.queued, asked = st.asked;
    memcpy(queue, st.queue, sizeof(queue));
    for (unsigned i = 0; i < CRON_MAX; i++) {
        was[i].line = tab[i].used ? line_hash(i + 1) : 0;
        was[i].uid = tab[i].uid;
    }
    st.unread = NULL;
    st.card = card;
    table_load();
    for (unsigned i = 0; i <= queued; i++) {    // the last is `cron run`'s, which may be off
        unsigned n = i < queued ? queue[i] : asked;
        if (!n)
            continue;
        const entry_t *e = &tab[n - 1];
        if (!e->used || line_hash(n) != was[n - 1].line || e->uid != was[n - 1].uid || (i < queued && !e->on))
            log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: entry %u not started: %s", n,
                    st.unread ? "the card's table can't be read" : "the card's table has it no more, or off");
        else if (i < queued)
            st.queue[st.queued++] = queue[i];
        else
            st.asked = (uint8_t)asked;
    }
    cron_port_boot_note();
}

// Before anything starts: the table is that of the card in the socket. With no card mounted (it failed, or was
// taken out) the one that is in is mounted first, as an entry's own line would do, and its table read.
// False: nothing may start now. A card is in but can't be mounted: what waits goes on waiting (tried
// again after MOUNT_RETRY_US). With no card at all entries start: their lines may need none.
static bool table_follow(void) {
    uint32_t card = cron_port_card();
    if (!st.card || card == st.card || (!card && st.no_card))
        return true;
    if (!card) {
        uint64_t now = shell_now_us();
        if (st.mount_us && now < st.mount_us)
            return false;
        cron_mount_t m = cron_port_mount();
        st.no_card = m == CRON_MOUNT_NONE;      // one try a poll
        if (st.no_card) {
            st.mount_us = 0;
            return true;
        }
        if (m == CRON_MOUNT_FAILED) {
            if (!st.mount_us)
                log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                        "cron: entries wait: the card can't be mounted (tried every %u s)",
                        (unsigned)(MOUNT_RETRY_US / 1000000u));
            st.mount_us = shell_now_us() + MOUNT_RETRY_US;
            return false;
        }
        card = cron_port_card();
    }
    table_reload(card);
    return !st.unread;
}

// Entry n's turn. Its program may have nothing to run on: skipped, as an entry is that comes due while it runs.
static void start_or_skip(unsigned n) {
    if (cron_port_core1() != CRON_CORE1_TAKEN || !line_of_program(tab[n - 1].what)) {
        task_start(n);
        return;
    }
    note_set(&tab[n - 1], NOTE_CORE1);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: entry %u skipped: core 1 is taken ('ps')", n);
}

// The next of the waiting entries, while nothing runs: still there and on, cron still on.
static void queue_start(void) {
    while (!run && st.queued) {
        if (core1_ending() || !table_follow())
            return;
        if (!st.queued)
            return;
        unsigned n = queue_next();
        queue_drop(n);
        tab[n - 1].wait_said = false;
        if (!tab[n - 1].used || !tab[n - 1].on)
            continue;
        if (cron_port_off())
            off_skip(n);
        else
            start_or_skip(n);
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
    note_set(&tab[n - 1], NOTE_CRASH);
    const char *why = table_save();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
            "cron: entry %u was running at the crash (%s): disabled ('cron run %u' tries it, "
            "'cron enable %u' puts it back)%s%s",
            n, crash, n, n, why ? "; not saved: " : "", why ? why : "");
}

// The loop's next pass by cron's next time but the minute (wake-on-event.md §2.1): the table's
// retry, the task's limit, a Lua task's stop grace. A Lua task's end wakes the loop (core 1).
static void poll_due(void) {
    if (st.unread && cron_port_card())      // without a card there is nothing to read again
        loop_due(st.unread_us + st.retry_us);
    if (st.mount_us && !run && !cron_port_card() && (st.queued || st.asked))
        loop_due(st.mount_us);
    if (!run)
        return;
    if (run->lua && run->stop[0])           // asked to stop already: the limit may be past
        loop_due(run->stop_us + CRON_LUA_GRACE_S * 1000000ull);
    else
        loop_due(run->start_us + (uint64_t)run->limit * 60u * 1000000u);
}

void cron_poll(void) {
    latch_marker();
    st.no_card = false;
    uint32_t card = cron_port_card();
    if (card && (card != st.card ||
                 (st.unread && shell_now_us() - st.unread_us >= st.retry_us))) {
        if (card != st.card)        // another card: said again if it can't be read either
            table_reload(card);
        else
            table_load();
        if (!st.marker_checked && !st.unread) {
            st.marker_checked = true;
            check_marker();
        }
    }
    if (run)
        task_step();
    if (!run && st.asked && !core1_ending()) {      // `cron run`, even when the entry or cron is off
        unsigned n = table_follow() ? st.asked : 0;
        if (n) {
            st.asked = 0;
            start_or_skip(n);
        }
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

const char *cron_switch_all_off(unsigned *count, unsigned *removed) {
    *count = 0;
    *removed = 0;
    uint32_t card = cron_port_card();
    if (!card)
        return "no card is mounted";
    if (run)
        return "a task is running";
    // The table as the card has it now, read again: this is the file about to change.
    st.card = card;
    st.unread = NULL;
    adopting = true;
    table_load();
    adopting = false;
    if (st.unread)
        return st.unread;
    // Lines that didn't load are kept as they are, and can't be switched off in their text (what
    // is wrong with one decides where its "on" is, if it has one): a card with any is refused,
    // since a later change (a file it names) might make one run. The log has each (table_load()).
    if (st.kept_len)
        return "/var/conf/cron.tab has lines that don't load (the log says which): root fixes or "
               "removes them, then runs 'sd adopt' again";
    // The table's uids are the card's, which the users here may not be (§6): the entries that
    // aren't root's are removed, root's switched off (they would run as root).
    unsigned off = 0, gone = st.dropped_users;
    for (int i = 0; i < CRON_MAX; i++) {
        if (!tab[i].used)
            continue;
        if (tab[i].uid) {
            entry_clear(&tab[i]);
            gone++;
        } else if (tab[i].on) {
            tab[i].on = false;
            off++;
        }
    }
    if (!off && !gone)
        return NULL;
    const char *why = table_save();
    if (why) {
        table_load();                           // as it was: the file is unchanged
        return why;
    }
    // The card is adopted now (the caller sets it next), its table without the users' entries.
    *count = off;
    *removed = gone;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: sd adopt switched off %u entr%s of root's and "
            "removed %u of users'", off, off == 1 ? "y" : "ies", gone);
    return NULL;
}

unsigned cron_user_removed(uint16_t uid, bool *stopped) {
    *stopped = false;
    unsigned gone = 0;
    // Their task goes with them, its entry deleted before or not.
    if (run && run->uid && (uid == CRON_ALL_USERS || run->uid == uid)) {
        task_stop("its user was removed");
        *stopped = true;
    }
    for (unsigned i = 0; i < CRON_MAX; i++) {
        entry_t *e = &tab[i];
        if (!e->used || !e->uid || (uid != CRON_ALL_USERS && e->uid != uid))
            continue;
        queue_drop(i + 1);
        if (st.asked == i + 1)
            st.asked = 0;
        entry_clear(e);
        gone++;
    }
    if (!gone)
        return 0;
    const char *why = table_save();
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "cron: %u entr%s removed with %s%s%s", gone,
            gone == 1 ? "y" : "ies", uid == CRON_ALL_USERS ? "the users" : "their user",
            why ? "; not saved: " : "", why ? why : "");
    return gone;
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

// The boot script isn't an entry, but root looks here for what the board runs by itself, and wouldn't look in the log.
static __attribute__((noinline)) void list_boot(shell_t *sh) {
    char todo[CRON_BOOT_TODO];
    const char *why = cron_port_boot_refused(todo, sizeof(todo));
    if (why)
        shell_printf(sh, "the boot script doesn't start: %s %s. First %s\n", CARD_AUTORUN, why, todo);
}

static void list(shell_t *sh) {
    bool any = false;
    if (shell_is_root(sh))
        list_boot(sh);
    for (unsigned n = 1; n <= CRON_MAX; n++) {
        const entry_t *e = &tab[n - 1];
        if (!e->used || !mine(sh, e))
            continue;
        any = true;
        // The user= is for root, who sees whose each is; a user's own list has only theirs.
        cron_line_t l = {.num = n, .sched = e->sched, .limit = entry_limit(e),
                         .uid = shell_is_root(sh) ? e->uid : 0, .on = e->on, .what = e->what};
        char line[SHELL_LINE_MAX + 64];
        cron_line_format(&l, line, sizeof(line));
        termtext_line(line, sizeof(line) - 1, line);
        shell_printf(sh, "%s\n", line);
        char who[SHELL_USER_MAX + 1];
        if (l.uid && cron_port_user(l.uid, who, sizeof(who)))
            shell_printf(sh, "    of %s\n", who);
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
        char name[GONE_NAME], gone[GONE_SAID];
        if (gone_command(e->what, name, gone)) {
            shell_printf(sh, "    refused: %s\n", gone);
            continue;
        }
        char *said = e->uid ? NULL : heap_alloc(HEAP_SHELL, OTHERS_SAID);
        if (said && others_can_change(e, said, OTHERS_SAID))
            shell_printf(sh, "    refused: %s\n", said);
        else if (said)
            said[0] = '\0';
        if (!said || !said[0] || e->note != NOTE_OTHERS)
            note_shown(sh, n, e, "    ");
        heap_release(HEAP_SHELL, said);
    }
    // A line the table couldn't read is root's: only root sees it (§8.1).
    if (shell_is_root(sh))
        EACH_KEPT_K {
            char text[100 + 1];
            kept_text(k, kept_line(k), text, sizeof(text));
            termtext_line(text, sizeof(text) - 1, text);
            shell_printf(sh, "not loaded, kept in the file: %s\n", text);
            any = true;
        }
    if (st.unread) {
        shell_eprintf(sh, "cron: /var/conf/cron.tab couldn't be read (%s): no entries until it "
                          "can be (tried again every %u s), and no changes\n",
                      st.unread, (unsigned)(st.retry_us / 1000000u));
        shell_job_failed(sh);
    } else if (!any)
        shell_eprintf(sh, "cron: no entries ('cron add' adds one; 'man cron')\n");
}

static void status(shell_t *sh) {
    shell_eprintf(sh, "cron: %s\n", cron_port_off()                ? "off (cron on turns it on)"
                                   : !cron_port_clock_checked() ? "on, waiting for the clock"
                                                                  : "on");
    if (run && !run_mine(sh)) {
        shell_printf(sh, "running: nothing of yours\n");   // another user's task isn't shown
    } else if (run) {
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
    if (st.asked && mine(sh, &tab[st.asked - 1]))
        shell_printf(sh, "queued by cron run: entry %u\n", st.asked);
    unsigned shown_q = 0, total_q = 0;
    for (unsigned i = 0; i < st.queued; i++)
        total_q += mine(sh, &tab[st.queue[i] - 1]);
    for (unsigned i = 0; i < st.queued; i++) {
        if (!mine(sh, &tab[st.queue[i] - 1]))
            continue;
        bool last = shown_q + 1 == total_q;
        shell_printf(sh, "%s%u%s", shown_q ? ", " : "waiting for its turn: entry ",
                     st.queue[i], last ? "\n" : "");
        shown_q++;
    }
    // What didn't run, said to its owner (§8.1): root's list has them all.
    for (unsigned n = 1; n <= CRON_MAX; n++)
        if (tab[n - 1].used && tab[n - 1].note && mine(sh, &tab[n - 1])) {
            char lead[24];
            snprintf(lead, sizeof(lead), "entry %u: ", n);
            note_shown(sh, n, &tab[n - 1], lead);
        }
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
            if (!tab[i].used || !tab[i].on || shown_n[i] || !mine(sh, &tab[i]) ||
                !cron_next(&tab[i].sched, local, &t))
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
        shell_job_misused(sh);
        return 0;
    }
    char *end;
    unsigned long n = strtoul(argv[2], &end, 10);
    // Another user's entry answers as one that isn't there (§8.1).
    if (*end || !*argv[2] || n < 1 || n > CRON_MAX || !tab[n - 1].used || !mine(sh, &tab[n - 1])) {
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
// spaces; several joined with spaces, each quoted again where it must be to be the same word at the
// run (shell_args_line()): a ~ or a pattern typed bare stays bare and is looked up at each run.
static const char *what_join(shell_t *sh, char **argv, int argc, char *buf, size_t size) {
    if (argc == 1) {
        // Without the spaces before it, which a load skips (cron_line_parse()): the line in RAM
        // is then the one a reload gives, and the crash marker's hash of it matches (#890).
        const char *w = argv[0] + strspn(argv[0], " ");
        snprintf(buf, size, "%s", w);
        return strlen(w) < size ? NULL : "the line is too long";
    }
    return shell_args_line(sh, argc, argv, buf, size) ? NULL : "the line is too long";
}

// The scripts the last add_check() found that someone but the entry's user and root may change
// (each `sh <file>` of the line, or its `lua <file>`), resolved, and why: for `cron add`'s warning
// (§8.1). A line with more than CHK_WARNS of them names the first.
#define CHK_WARNS 4
typedef struct {
    char path[SHELL_PATH_MAX];
    const char *why;
} chk_warn_t;
static chk_warn_t *chk_warn;        // CHK_WARNS of them, from the first found until `cron add` ends
static unsigned chk_warns, chk_warns_more;
static bool chk_others;             // it refused the line for such a script: root's

static void chk_clear(void) {
    if (chk_warn)
        heap_release(HEAP_SHELL, chk_warn);
    chk_warn = NULL;
    chk_warns = chk_warns_more = 0;
    chk_others = false;
}

static void chk_script_found(uint16_t uid, const char *path) {
    const char *why = cron_port_untrusted(uid, path, NULL, 0);
    if (!why)
        return;
    if (!chk_warn)
        chk_warn = heap_alloc(HEAP_SHELL, CHK_WARNS * sizeof(*chk_warn));
    if (!chk_warn || chk_warns == CHK_WARNS) {      // without memory they are counted
        chk_warns_more++;
        return;
    }
    snprintf(chk_warn[chk_warns].path, sizeof(chk_warn[0].path), "%s", path);
    chk_warn[chk_warns++].why = why;
}

// Root's: refused, as each run would be (cron_refuses()).
static __attribute__((noinline)) bool others_why(const char *path, char *why, size_t size) {
    char at[SHELL_PATH_MAX];
    const char *no = cron_port_untrusted(0, path, at, sizeof(at));
    if (no)
        others_say(why, size, path, no, at);
    chk_others = no;
    return no;
}

// Has the line a word, as a part's first or after a `|`, that is no command, no filter and no /var/bin/<program>? A file's name or
// path, a pattern, a `$?` or a mistake: what such a word runs, if anything, can change after the line was added (run-by-name.md §5).
static bool names_script(const char *what) {
    char word[2];
    return shell_line_unknown_words(what, word, sizeof(word)) != 0;
}

static const char GIVE_PATH[] = "give the path (lua <file>, sh <file>, native <file>, or /var/bin/<program>)";

// Each name of an installed program in `what`, where a command stands, becomes its whole path: the line means the same file for as
// long as it is in the table, whatever is added to a `bin` or to the commands. What isn't one stays, for add_check() to refuse.
// A name in quotes stays too. Its own frame: the buffers are kept for this alone.
static __attribute__((noinline)) void put_paths(char *what, size_t size, const fs_cred_t *who, uint16_t uid) {
    char word[BYNAME_NAME_MAX + 2], longer[SHELL_LINE_MAX + 1];
    const size_t dir = sizeof(BYNAME_SYSTEM_DIR "/") - 1;
    for (;;) {
        const unsigned left = shell_line_unknown_words(what, word, sizeof(word));
        if (!left || !byname_name_ok(word) || !cron_port_installed(who, uid, word))
            return;
        const size_t len = strlen(what), n = strlen(word);
        const char *at = what;
        if (len + dir >= size || len + dir >= sizeof(longer))
            return;
        // Which of the places that read so is the command: where the path leaves one unknown word less.
        for (; (at = strstr(at, word)); at++) {
            if ((at != what && !strchr(" |;&", at[-1])) || (at[n] && !strchr(" |;&<>", at[n])))
                continue;
            snprintf(longer, sizeof(longer), "%.*s" BYNAME_SYSTEM_DIR "/%s", (int)(at - what), what, at);
            char other[2];
            if (shell_line_unknown_words(longer, other, sizeof(other)) == left - 1)
                break;
        }
        if (!at)
            return;
        memcpy(what, longer, len + dir + 1);
    }
}

// The add check (§3.2, §4, §8.1): NULL, or why the line is refused, for the entry of `uid` (root's
// lines may be anything root may type over SSH, a user's only what they may). `cwd` is where a
// relative path starts, the user's home. With `probe` (`cron add`) a script the line names must
// be one that user may run, read and execute (permissions.md §3): the same test the run makes,
// so that a mistake shows at once; but not a relative path behind a `cd` in the line. A table's load asks without it: a file that isn't marked yet is
// no reason to set an entry aside, and the test that counts is the run's.
static const char *add_check(const char *what, char *why, size_t size, bool probe, uint16_t uid,
                             const char *cwd) {
    char text[SHELL_LINE_MAX + 1];
    chk_clear();
    const fs_cred_t *who = probe ? cron_port_cred(uid) : NULL;
    if (probe && !who) {
        snprintf(why, size, "no credential record for this user: the board needs a restart");
        return why;
    }
    if (strlen(what) > SHELL_LINE_MAX) {
        snprintf(why, size, "line over %d bytes", SHELL_LINE_MAX);
        return why;
    }
    words_t w;
    size_t at_part = 0;
    bool list = false;                          // several parts (`a && b`): each is a line of its own
    while (words_next_part(what, &at_part, text, sizeof(text))) {
        list |= what[at_part] != '\0';
        if (words_split(text, &w))
            break;                              // said below
        // A Lua task is the whole line, `lua [-p | -s] [-m <size>] [-f] <file>` (#1137): not -e, and not lua
        // after a pipe (it reads one: `... | lua <file>`), whatever runs before. -p on a board
        // without PSRAM is refused when it starts (logged).
        if (w.v[0] && !strcmp(w.v[0], "lua") && list) {
            snprintf(why, size, "%s", LUA_TASK_USE);
            return why;
        }
        if (w.v[0] && !strcmp(w.v[0], "lua")) {
            char path[SHELL_PATH_MAX], file[65];
            script_opts_t o;
            const char *bad = lua_line(what, cwd, path, sizeof(path), &o, file, sizeof(file));
            if (bad && !probe && !strcmp(bad, NO_HOME))
                return NULL;                    // the run's to say: a load knows no home
            if (bad) {
                snprintf(why, size, "%s", bad);
                return why;
            }
            if (probe && !cron_port_has_lua())  // one in the table stays there, and each run is refused
                return NO_LUA;
            const char *no = probe ? cron_port_may_run(who, path) : NULL;
            if (no) {
                snprintf(why, size, "%.64s: %s", file, no);
                return why;
            }
            if (probe && uid)
                chk_script_found(uid, path);
            else if (probe && others_why(path, why, size))
                return why;
            return NULL;
        }
        for (int i = 1; i < w.n; i++)
            if (w.v[i] && w.kind[i - 1] == WORD_PIPE && !strcmp(w.v[i], "lua")) {
                snprintf(why, size, "%s", LUA_TASK_USE);
                return why;
            }
    }
    char name[GONE_NAME], said[GONE_SAID];
    const bool gone = gone_command(what, name, said);
    if (gone && !probe)
        return NULL;                            // one in the table stays there, as a Lua script's without Lua
    if (gone && !SOS_HAVE_NATIVE) {
        snprintf(why, size, "%s", said);
        return why;
    }
    if (gone && !cron_port_installed(who, 0, name)) {       // in /var/bin: then the user's own bin has one too, and a path is asked for
        snprintf(why, size, BYNAME_NOW_PROGRAM, BYNAME_NOW_ARGS(name, byname_package(name)));
        return why;
    }
    // A word that no table knows, where a command stands. A schedule doesn't change meaning when a
    // file is added to a `bin` (run-by-name.md §5, decision C).
    if (names_script(what))
        return GIVE_PATH;
    // Root's line may be anything root may type over SSH: not the console's own (users.md §8.2);
    // a user's what they may.
    const char *bad = shell_sub_check_as(uid ? 0 : SHELL_ROOT, what, why, size);
    if (bad)
        return bad;
    at_part = 0;
    bool moved = false;                         // a part before it was a `cd`
    while (words_next_part(what, &at_part, text, sizeof(text))) {
        if (words_split(text, &w) || !w.v[0])
            return "no command";
        for (int i = 0; i < w.n; i++) {
            if (!w.v[i] || (i && w.kind[i - 1] != WORD_PIPE))
                continue;
            const bool program = !strcmp(w.v[i], "native"), installed = byname_is_system_path(w.v[i]);
            if (!program && !installed && strcmp(w.v[i], "sh"))
                continue;
            int at = installed ? i : i + 1;
            if (program && at < w.n && w.v[at] && !strcmp(w.v[at], "-m"))
                at += 2;                // its size is looked at when it starts
            if (at >= w.n || !w.v[at]) {
                snprintf(why, size, "%s needs a file", w.v[i]);
                return why;
            }
            if (moved && w.v[at][0] != '/' && !(w.kind[at] & WORD_HOME))
                continue;               // from where the `cd` leads: looked at when it starts
            char path[SHELL_PATH_MAX];
            const char *bad_path = task_path(cwd, &w, at, path, sizeof(path));
            if (bad_path && !probe && !strcmp(bad_path, NO_HOME))
                continue;
            if (bad_path) {
                snprintf(why, size, "%.64s%s%s", strcmp(bad_path, NO_HOME) ? w.v[at] : "",
                         strcmp(bad_path, NO_HOME) ? ": " : "", bad_path);
                return why;
            }
            const char *no = probe ? who ? cron_port_may_run(who, path) : "no credential record" : NULL;
            if (no) {
                snprintf(why, size, "%.64s: %s", w.v[at], no);
                return why;
            }
            if (installed && probe && !cron_port_installed(who, 0, w.v[i] + sizeof(BYNAME_SYSTEM_DIR "/") - 1))
                return GIVE_PATH;       // a script there
            if (probe && uid)
                chk_script_found(uid, path);
            else if (probe && others_why(path, why, size))
                return why;
        }
        moved |= !strcmp(w.v[0], "cd");
    }
    return NULL;
}

// Root's entry as it is on the card now: whether its next run would be refused for what its line names.
static bool others_can_change(const entry_t *e, char *said, size_t size) {
    char home[SHELL_PATH_MAX];
    cron_port_home(e->uid, "root", home, sizeof(home));
    (void)add_check(e->what, said, size, true, e->uid, home);
    bool others = chk_others;
    chk_clear();
    return others;
}

#define USER_ENTRIES 4              // an ordinary user's entries at most (§8.1)
#define USERS_ENTRIES 12            // and the ordinary users' together: 4 are always root's

// Is one of the line's parts `reboot`? Its own frame: the buffers are kept for this alone.
static __attribute__((noinline)) bool has_reboot(const char *what) {
    char part[SHELL_LINE_MAX + 1];
    for (size_t at = 0; words_next_part(what, &at, part, sizeof(part));)
        if (!strcmp(part, "reboot"))
            return true;
    return false;
}

static bool add(shell_t *sh, int argc, char **argv) {
    // Whose entry: the caller's, or for root with -u a user's (never from the line, §8.1).
    int first = 2;
    uint16_t uid = shell_uid(sh);
    char who[SHELL_USER_MAX + 1];
    if (argc > 2 && !strcmp(argv[2], "-u")) {
        if (!shell_is_root(sh)) {
            shell_eprintf(sh, "cron: add -u is root's: an entry is the caller's own\n");
            return false;
        }
        if (argc <= 3) {
            shell_eprintf(sh, "usage: cron add -u <user> <schedule> [limit=<minutes>] -- "
                              "<command line>\n");
            shell_job_misused(sh);
            return false;
        }
        int found = cron_port_uid(argv[3]);
        if (found < 0) {
            shell_eprintf(sh, "cron: no user %s\n", argv[3]);
            return false;
        }
        uid = (uint16_t)found;
        first = 4;
    }
    if (!cron_port_user(uid, who, sizeof(who))) {
        shell_eprintf(sh, "cron: an entry needs a user\n");
        return false;
    }
    int dash = first;
    while (dash < argc && strcmp(argv[dash], "--"))
        dash++;
    if (dash >= argc - 1 || dash == first) {
        shell_eprintf(sh, "usage: cron add %s<schedule> [limit=<minutes>] -- <command line>\n",
                      shell_is_root(sh) ? "[-u <user>] " : "");
        shell_job_misused(sh);
        return false;
    }
    char sched_text[96];
    size_t n = 0;
    for (int i = first; i < dash; i++) {
        int k = snprintf(sched_text + n, sizeof(sched_text) - n, "%s%s", i > first ? " " : "",
                         argv[i]);
        if (k < 0 || (size_t)k >= sizeof(sched_text) - n) {
            shell_eprintf(sh, "cron: the schedule is too long\n");
            return false;
        }
        n += (size_t)k;
    }
    cron_line_t l = {.limit = CRON_LIMIT_DEFAULT, .on = true};
    char why[OTHERS_SAID];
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
        return false;
    }
    if (uid && l.limit > CRON_LIMIT_DEFAULT) {
        shell_eprintf(sh, "cron: a user's task may run %d minutes at most: limit=%d or less\n",
                      CRON_LIMIT_DEFAULT, CRON_LIMIT_DEFAULT);
        return false;
    }
    char what[SHELL_LINE_MAX + 1];
    const char *bad = what_join(sh, argv + dash + 1, argc - dash - 1, what, sizeof(what));
    // The table is root's file and a user's text goes into it: a control character would start
    // another line there (§8.1).
    for (const char *c = what; !bad && *c; c++)
        if ((unsigned char)*c < 0x20 || *c == 0x7f)
            bad = "the line has a control character";
    char home[SHELL_PATH_MAX];
    cron_port_home(uid, who, home, sizeof(home));
    const fs_cred_t *cred = cron_port_cred(uid);
    if (!bad && cred)
        put_paths(what, sizeof(what), cred, uid);
    if (!bad)
        bad = add_check(what, why, sizeof(why), true, uid, home);
    if (bad) {
        shell_eprintf(sh, "cron: %s\n", bad);
        return false;
    }
    // At most 4 entries for a user and 12 for the users together (§8.1).
    if (uid) {
        unsigned mine_n = 0, users_n = 0;
        for (int i = 0; i < CRON_MAX; i++)
            if (tab[i].used && tab[i].uid) {
                users_n++;
                mine_n += tab[i].uid == uid;
            }
        if (mine_n >= USER_ENTRIES) {
            shell_eprintf(sh, "cron: %s %d entries, the most a user has ('cron del' one)\n",
                          uid == shell_uid(sh) ? "you have" : "that user has", USER_ENTRIES);
            return false;
        }
        if (users_n >= USERS_ENTRIES) {
            shell_eprintf(sh, "cron: the table is full (%d entries)\n", CRON_MAX);
            return false;
        }
    }
    // Not a deleted entry's number while its task still runs: the end and a crash name it. Nor
    // a number a line that didn't load has: it is root's, and a `del` of the entry would let it
    // load as this one (§8.1).
    unsigned num = 0;
    for (unsigned i = 1; i <= CRON_MAX && !num; i++) {
        bool kept = false;
        EACH_KEPT_K
            kept |= kept_num(k) == i;
        if (!tab[i - 1].used && !(run && run->num == i) && !kept)
            num = i;
    }
    if (!num) {
        shell_eprintf(sh, "cron: the table is full (%d entries)\n", CRON_MAX);
        return false;
    }
    l.num = num;
    l.uid = uid;
    l.what = what;
    if (!entry_set(&tab[num - 1], &l)) {
        shell_eprintf(sh, "cron: not enough memory\n");
        return false;
    }
    if (!saved(sh)) {
        entry_clear(&tab[num - 1]);
        return false;
    }
    char next[48];
    next_shown(&tab[num - 1], next, sizeof(next));
    shell_eprintf(sh, "cron: entry %u added: next run %s\n", num, next);
    // A script that someone but the entry's user and root may change gives them the user's rights
    // at every run (§8.1): said, not refused. (A program or `sh` script of root's was refused above.)
    for (unsigned i = 0; i < chk_warns; i++)
        shell_eprintf(sh, "cron: warning: %.100s %s: whoever can change it gets %s's rights at "
                          "every run\n", chk_warn[i].path, chk_warn[i].why, uid ? who : "root");
    if (chk_warns_more)
        shell_eprintf(sh, "cron: warning: %u%s script%s the line runs can be changed by others too\n",
                      chk_warns_more, chk_warns ? " more" : "", chk_warns_more == 1 ? "" : "s");
    // `at boot` and a reboot in the line: each boot's run would fail, a reboot being refused
    // so soon after boot (#769). Said, not refused: a word is all that is seen here.
    bool reboots = false;
    for (int i = dash + 1; i < argc && !reboots; i++)
        reboots = !strcmp(argv[i], "reboot");
    if (l.sched.kind == CRON_BOOT && (reboots || has_reboot(what)))
        shell_eprintf(sh, "cron: note: a scheduled task may reboot only after %u s up, so this "
                          "entry's reboot will be refused at each boot\n",
                      (unsigned)CRON_REBOOT_MIN_S);
    // What was added, as the entry's "started" line shows it: the schedule, and the start of the
    // line (cut, made printable by the log). The schedule first: it is short, the line is not.
    char when[64], shown[WHAT_SHOWN + 1];
    cron_sched_format(&tab[num - 1].sched, when, sizeof(when));
    what_shown(what, shown, sizeof(shown));
    if (uid != shell_uid(sh))
        shell_log_change(sh, "cron: entry %u added for %s: %s '%s'", num, who, when, shown);
    else
        shell_log_change(sh, "cron: entry %u added: %s '%s'", num, when, shown);
    return true;
}

// cron del <n>: the entry, and the kept lines with its number (they would load as entry n
// once it is gone).
static bool del(shell_t *sh, int argc, char **argv) {
    if (argc != 3) {
        shell_eprintf(sh, "usage: cron del <n>\n");
        shell_job_misused(sh);
        return false;
    }
    char *end;
    unsigned long n = strtoul(argv[2], &end, 10);
    if (*end || !*argv[2] || n < 1 || n > CRON_MAX) {
        shell_eprintf(sh, "cron: no entry %s\n", argv[2]);
        return false;
    }
    // A user's own entry only; the lines that didn't load are root's, and root's `del` of a number
    // takes them along (they would load as that entry once it is gone): a user's can't, so it
    // waits for root (§8.1).
    bool root = shell_is_root(sh);
    if (!root) {
        if (!tab[n - 1].used || !mine(sh, &tab[n - 1])) {
            shell_eprintf(sh, "cron: no entry %s\n", argv[2]);
            return false;
        }
        EACH_KEPT_K
            if (kept_num(k) == n) {
                shell_eprintf(sh, "cron: entry %lu can't be deleted now: ask root ('cron' lists "
                                  "the lines that didn't load)\n", n);
                return false;
            }
    }
    // The kept lines without those numbered n.
    char *kept = NULL;
    size_t kept_len = 0;
    unsigned dropped = 0;
    if (st.kept_len) {
        kept = heap_alloc(HEAP_SHELL, st.kept_len + 1);
        if (!kept) {
            shell_eprintf(sh, "cron: not enough memory\n");
            return false;
        }
        EACH_KEPT_K {
            size_t len = kept_line(k) + 1;
            if (root && kept_num(k) == n)
                dropped++;
            else {
                memcpy(kept + kept_len, k, len);
                kept_len += len;
            }
        }
        kept[kept_len] = 0;
    }
    entry_t *e = &tab[n - 1];
    if (!e->used && !dropped) {
        if (kept)
            heap_release(HEAP_SHELL, kept);
        shell_eprintf(sh, "cron: no entry %s\n", argv[2]);
        return false;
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
        return false;
    }
    if (old_kept) {
        for (const char *k = old_kept; k < old_kept + old_len;) {
            size_t len = (size_t)((const char *)memchr(k, '\n', old_len - (size_t)(k - old_kept)) - k);
            if (kept_num(k) == n)
                kept_log(k, len, "cron del");
            k += len + 1;
        }
        heap_release(HEAP_SHELL, old_kept);
    }
    if (keep.what) {
        char when[64], shown[WHAT_SHOWN + 1];
        cron_sched_format(&keep.sched, when, sizeof(when));
        what_shown(keep.what, shown, sizeof(shown));
        char of[SHELL_USER_MAX + 8] = "";
        if (keep.uid != shell_uid(sh) && cron_port_user(keep.uid, of + 4, sizeof(of) - 4))
            memcpy(of, " of ", 4);
        else
            of[0] = 0;
        shell_log_change(sh, "cron: entry %lu%s deleted: %s '%s'", n, of, when, shown);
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
    return true;
}

static void cron_command(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : NULL;
    // The caller's own entries: a user, or root (§8.1). A shell with no user has none.
    if (!sh->io || (!shell_is_root(sh) && shell_uid(sh) == SHELL_UID_NOBODY)) {
        shell_eprintf(sh, "cron: scheduled tasks are a user's\n");
        shell_job_failed(sh);
        return;
    }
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
        if (!run && st.asked && mine(sh, &tab[st.asked - 1])) {
            shell_eprintf(sh, "cron: entry %u won't run: it hadn't started\n", st.asked);
            st.asked = 0;
            return;
        }
        // Another user's task isn't shown to a user, so it isn't there for their stop (§8.1).
        if (!run_mine(sh)) {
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
        shell_job_misused(sh);
        return;
    }
    // The scheduler's own switch is root's; the rest is the caller's own entries.
    if ((!strcmp(sub, "on") || !strcmp(sub, "off")) && !shell_require_root(sh))
        return;
    if (!strcmp(sub, "add")) {
        if (!add(sh, argc, argv))
            shell_job_failed(sh);
        chk_clear();
        return;
    }
    if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
        bool off = !strcmp(sub, "off");
        bool stop = argc == 3 && off && !strcmp(argv[2], "--stop");
        if (argc > 3 || (argc == 3 && !stop)) {
            shell_eprintf(sh, "usage: cron on | off [--stop]\n");
            shell_job_misused(sh);
            return;
        }
        const char *err = cron_port_set_off(off);
        if (err) {
            shell_eprintf(sh, "cron: the setting couldn't be saved: %s\n", err);
            shell_job_failed(sh);
            return;
        }
        shell_log_change(sh, "cron: %s", off ? "off" : "on");
        const bool own = run && sh == &run->sh;     // a task's own line: its runner is in use
        if (stop && run && !own)
            task_stop("cron off --stop");
        shell_eprintf(sh, "cron: %s%s\n", off ? "off" : "on",
                      !off || !run ? ""
                      : own && stop ? " (this task finishes: it can't stop itself)"
                      : stop       ? " (the running task is stopping)"
                                   : " (the running task finishes: cron off --stop ends it)");
        return;
    }
    if (!strcmp(sub, "del")) {
        if (!del(sh, argc, argv))
            shell_job_failed(sh);
        return;
    }
    unsigned n = entry_arg(sh, argc, argv);
    if (!n) {
        shell_job_failed(sh);
        return;
    }
    entry_t *e = &tab[n - 1];
    if (!strcmp(sub, "run")) {
        // A user's run obeys the scheduler's switch, which root's `run` ignores (§8.1).
        if (!shell_is_root(sh) && cron_port_off()) {
            shell_eprintf(sh, "cron: cron is off (root turns it on)\n");
            shell_job_failed(sh);
            return;
        }
        // Whose it is isn't said to another user (§8.1).
        if (run) {
            if (run_mine(sh))
                shell_eprintf(sh, "cron: entry %u is running: one task at a time\n", run->num);
            else
                shell_eprintf(sh, "cron: a task is running: one task at a time\n");
            shell_job_failed(sh);
            return;
        }
        if (st.asked) {
            if (mine(sh, &tab[st.asked - 1]))
                shell_eprintf(sh, "cron: entry %u is queued to run: one task at a time\n",
                              st.asked);
            else
                shell_eprintf(sh, "cron: a task is queued to run: one task at a time\n");
            shell_job_failed(sh);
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
        shell_job_failed(sh);
        return;
    }
    if (on)
        note_set(e, NOTE_NONE);
    shell_log_change(sh, "cron: entry %u %s", n, on ? "enabled" : "disabled");
    shell_eprintf(sh, "cron: entry %u %s\n", n, on ? "enabled" : "disabled");
}

static const shell_word_t cron_words[] = {
    {"status", NULL, 0}, {"stop", NULL, 0},     {"add", NULL, 0},
    {"del", NULL, 0}, {"run", NULL, 0}, {"enable", NULL, 0},
    {"disable", NULL, 0}, {"on", NULL, SHELL_ROOT}, {"off", NULL, SHELL_ROOT},
    {NULL, NULL, 0},
};

const shell_cmd_t cron_commands[] = {
    {"cron", NULL, cron_command, cron_words, SHELL_KEEPS},
    {0},
};
