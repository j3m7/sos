// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// free, uname, date, sleep and df: what they show and how it is laid out is Linux's, so that a habit
// or a script's `awk '{print $4}'` finds its column. Each only shows something: the clock is
// `timectl`'s to set, and the details are in `mem`, `version` and `sd`.

#include "shell/info_cmds.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/settings.h"
#include "core/version.h"
#include "shell/options.h"
#include "shell/progline.h"
#include "shell/words.h"
#include "time/datefmt.h"
#include "time/timesync.h"
#include "time/tzshow.h"
#if SOS_HAVE_FILES
#include "files/asdir.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#endif

#define HUMAN_LEN 12            // progline_human()'s longest, "1023E", and an 'i'

static void misused(shell_t *sh, const char *who, const char *why, const char *usage) {
    shell_eprintf(sh, "%s: %s\nusage: %s\n", who, why, usage);
    shell_job_misused(sh);
}

// A word more than the command takes.
static void unexpected(shell_t *sh, const char *who, const char *word, const char *usage) {
    shell_eprintf(sh, "%s: ", who);
    shell_ewrite(sh, word, strlen(word));
    shell_eprintf(sh, ": not expected\nusage: %s\n", usage);
    shell_job_misused(sh);
}

// --- free ----------------------------------------------------------------------------------------

#define FREE_USAGE "free [-b | -k | -m | -h]"

static void free_row(shell_t *sh, const char *name, const size_t v[4], int unit) {
    shell_printf(sh, "%-8s", name);
    for (int i = 0; i < 4; i++) {
        char b[HUMAN_LEN + 1];
        if (unit == 'h') {
            progline_human(v[i], b, sizeof(b) - 1);
            strcat(b, v[i] < 1024 ? "B" : "i");
        } else {
            snprintf(b, sizeof(b), "%u",
                     (unsigned)(unit == 'b' ? v[i] : unit == 'm' ? v[i] >> 20 : v[i] >> 10));
        }
        shell_printf(sh, "%12s", b);
    }
    shell_printf(sh, "\n");
}

static void run_free(shell_t *sh, int argc, char **argv) {
    int unit = 'k';
    options_t o;
    options_begin(&o, argc, argv, "bkmh");
    for (int c; (c = options_next(&o)) != OPTIONS_END; unit = c)
        if (c == OPTIONS_BAD) {
            misused(sh, "free", o.why, FREE_USAGE);
            return;
        }
    if (o.at < argc) {
        unexpected(sh, "free", argv[o.at], FREE_USAGE);
        return;
    }
    // Linux's first three columns; what it has after them (shared, buff/cache) isn't here, and what
    // a request can get is.
    shell_printf(sh, "%8s%12s%12s%12s%12s\n", "", "total", "used", "free", "largest");
    heap_info_t h = heap_info();
    free_row(sh, "Mem:", (const size_t[]){h.total, h.used, h.total - h.used, heap_largest_free()}, unit);
    if (heap_pool_ready(HEAP_POOL_PSRAM)) {
        heap_pool_info_t p = heap_pool_info(HEAP_POOL_PSRAM);
        free_row(sh, "PSRAM:", (const size_t[]){p.total, p.used, p.free, p.largest}, unit);
    }
}

// --- uname ---------------------------------------------------------------------------------------

#define UNAME_USAGE "uname [-asnrvmo]"

static void run_uname(shell_t *sh, int argc, char **argv) {
    static const char order[] = "snrvmo";       // as they are printed, whatever the order asked in
    unsigned want = 0;
    options_t o;
    options_begin(&o, argc, argv, "asnrvmo");
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            misused(sh, "uname", o.why, UNAME_USAGE);
            return;
        }
        want |= c == 'a' ? (1u << (sizeof(order) - 1)) - 1 : 1u << (strchr(order, c) - order);
    }
    if (o.at < argc) {
        unexpected(sh, "uname", argv[o.at], UNAME_USAGE);
        return;
    }
    const char *const text[] = {"SOS", settings()->hostname,
                                strcmp(sos_describe, "unknown") ? sos_describe : sos_version,
                                SOS_BOARD_NAME, "armv8m", "SOS"};
    const char *gap = "";
    for (unsigned i = 0; i < sizeof(text) / sizeof(text[0]); i++)
        if ((want ? want : 1) & 1u << i) {
            shell_printf(sh, "%s%s", gap, text[i]);
            gap = " ";
        }
    shell_printf(sh, "\n");
}

// --- date ----------------------------------------------------------------------------------------

#define DATE_USAGE   "date [-u] [+<format>]"
#define DATE_OUT_MAX 256

static void run_date(shell_t *sh, int argc, char **argv) {
    bool utc = false;
    options_t o;
    options_begin(&o, argc, argv, "u");
    for (int c; (c = options_next(&o)) != OPTIONS_END; utc = true)
        if (c == OPTIONS_BAD) {
            misused(sh, "date", o.why, DATE_USAGE "; the clock is set with timectl");
            return;
        }
    const char *format = "%a %b %e %H:%M:%S %Z %Y";
    if (o.at < argc && argv[o.at][0] == '+')
        format = argv[o.at++] + 1;
    if (o.at < argc) {
        unexpected(sh, "date", argv[o.at], DATE_USAGE "; the clock is set with timectl");
        return;
    }
    char out[DATE_OUT_MAX];
    const char *bad;
    int n = datefmt(out, sizeof(out), format, (int64_t)time(NULL), utc ? NULL : tzshow_rule(), &bad);
    if (n < 0) {
        misused(sh, "date", *bad ? "the format has a conversion there isn't" : "the text is too long",
                DATE_USAGE);
        return;
    }
    if (!timesync_clock_set()) {
        shell_eprintf(sh, "date: the clock isn't set (timectl)\n");
        shell_job_failed(sh);
        return;
    }
    shell_write(sh, out, (size_t)n);
    shell_write(sh, "\n", 1);
}

// --- sleep ---------------------------------------------------------------------------------------

#define SLEEP_USAGE  "sleep <time>...  (seconds, or 5m, 1.5h, 2d)"
#define SLEEP_DIGITS 9          // before the point
#define SLEEP_MAX_S  999999999u // 31 years, whatever the unit: a line of them stays far below 64 bits of us

// "1.5", "10m": its microseconds added to *us. False if it isn't a time.
static bool sleep_add(const char *s, uint64_t *us) {
    uint64_t whole = 0, part = 0, unit = 1000000;
    unsigned digits = 0, places = 0;
    for (; *s >= '0' && *s <= '9'; s++, digits++)
        whole = digits < SLEEP_DIGITS ? whole * 10 + (unsigned)(*s - '0') : whole;
    if (digits > SLEEP_DIGITS)
        return false;
    if (*s == '.')
        for (s++; *s >= '0' && *s <= '9'; s++, digits++)
            if (places < 6) {                   // to the microsecond
                part = part * 10 + (unsigned)(*s - '0');
                places++;
            }
    if (!digits)
        return false;
    for (; places < 6; places++)
        part *= 10;
    uint64_t times = 1;
    switch (*s) {
    case 's': s++; break;
    case 'm': s++; times = 60; break;
    case 'h': s++; times = 3600; break;
    case 'd': s++; times = 86400; break;
    default: break;
    }
    if (*s || whole * times > SLEEP_MAX_S)
        return false;
    *us += (whole * unit + part) * times;
    return true;
}

static bool sleep_step(shell_t *sh, void *arg, bool cancel) {
    uint64_t *until = arg;
    if (!cancel && shell_now_us() < *until) {
        shell_job_wait_until(sh, *until);
        return true;
    }
    if (cancel)
        shell_job_failed(sh);
    heap_release(HEAP_SHELL, until);
    return false;
}

static void run_sleep(shell_t *sh, int argc, char **argv) {
    uint64_t us = 0;
    options_t o;
    options_begin(&o, argc, argv, "");
    if (options_next(&o) == OPTIONS_BAD) {
        misused(sh, "sleep", o.why, SLEEP_USAGE);
        return;
    }
    if (o.at == argc) {
        misused(sh, "sleep", "how long?", SLEEP_USAGE);
        return;
    }
    if (argc - o.at > 8) {                      // (SLEEP_MAX_S)
        misused(sh, "sleep", "too many times", SLEEP_USAGE);
        return;
    }
    for (int i = o.at; i < argc; i++)
        if (!sleep_add(argv[i], &us)) {
            misused(sh, "sleep", "not a time", SLEEP_USAGE);
            return;
        }
    uint64_t *until = heap_alloc(HEAP_SHELL, sizeof(*until));
    if (!until) {
        shell_eprintf(sh, "sleep: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    *until = shell_now_us() + us;
    shell_run_job(sh, sleep_step, until);
}

// --- df ------------------------------------------------------------------------------------------

#if SOS_HAVE_FILES
#define DF_USAGE "df [-h | -k] [<path>...]"

// Is `arg` there? Said if not. Its path is off run_df()'s frame.
static __attribute__((noinline)) bool df_there(shell_t *sh, const char *arg) {
    char path[SHELL_PATH_MAX];
    fs_stat_t st;
    fs_err_t err = FS_INVAL;
    const char *why = "path too long";
    if (path_resolve(sh->cwd, arg, path, sizeof(path))) {
        err = asdir_dots(files_cred(sh), sh->cwd, arg);
        if (err == FS_OK)
            err = fs_stat(files_cred(sh), path, &st);
        if (err == FS_OK && st.kind != FS_KIND_DIR && path_names_dir(arg))
            err = FS_NOTDIR;
        why = fs_strerror(err);
    }
    if (err == FS_OK)
        return true;
    shell_ewrite(sh, "df: ", 4);
    files_put_name(sh, true, arg);
    shell_eprintf(sh, ": %s\n", why);
    shell_job_failed_whole(sh);                 // the others are shown
    return false;
}

static void df_row(shell_t *sh, const sdcard_info_t *in, bool human) {
    uint64_t used = in->total - in->free;
    unsigned percent = in->total ? (unsigned)((used * 100 + in->total - 1) / in->total) : 0;
    if (human) {
        char t[HUMAN_LEN], u[HUMAN_LEN], a[HUMAN_LEN];
        progline_human(in->total, t, sizeof(t));
        progline_human(used, u, sizeof(u));
        progline_human(in->free, a, sizeof(a));
        shell_printf(sh, "%-14s %5s %5s %5s %3u%% /\n", "card", t, u, a, percent);
    } else {
        shell_printf(sh, "%-14s %9llu %8llu %9llu %3u%% /\n", "card", (unsigned long long)(in->total >> 10),
                     (unsigned long long)(used >> 10), (unsigned long long)(in->free >> 10), percent);
    }
}

// One file system, the card's: a path only has to be there.
static void run_df(shell_t *sh, int argc, char **argv) {
    bool human = false;
    options_t o;
    options_begin(&o, argc, argv, "hk");
    for (int c; (c = options_next(&o)) != OPTIONS_END; human = c == 'h')
        if (c == OPTIONS_BAD) {
            misused(sh, "df", o.why, DF_USAGE);
            return;
        }
    if (argc > SHELL_WORDS_MAX) {               // a pattern's names: each is a lookup in this one go
        misused(sh, "df", "too many paths (they are all on the one card)", DF_USAGE);
        return;
    }
    if (!sdcard_mount(sh))                      // says why, and fails the command
        return;
    sdcard_info_t in;
    if (!sdcard_info(&in) || !in.free_ok) {
        shell_eprintf(sh, "df: the card's free space can't be read\n");
        shell_job_failed(sh);
        return;
    }
    bool heading = false;
    for (int i = o.at; i < argc || i == o.at; i++) {
        if (i < argc && !df_there(sh, argv[i]))
            continue;
        if (!heading)
            shell_printf(sh, human ? "Filesystem      Size  Used Avail Use%% Mounted on\n"
                                   : "Filesystem     1K-blocks     Used Available Use%% Mounted on\n");
        heading = true;
        df_row(sh, &in, human);
    }
}
#endif

// echo <text>: prints it. `echo <text> > file` is the shell's redirect (shell/pipe.h).
// The words with a space between them, as far as the output has room: names in place of a pattern can
// be more than a slow client takes in one go. The text is the job's own, as the line's words are gone once
// the next line runs beside it (`&`, Ctrl-Z).
typedef struct {
    size_t len, at;
    char text[];
} echo_t;

static bool echo_step(shell_t *sh, void *arg, bool cancel) {
    echo_t *e = arg;
    if (!cancel && e->at < e->len) {
        int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
        if (space < 64) {
            shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
            return true;
        }
        size_t n = e->len - e->at < (size_t)space ? e->len - e->at : (size_t)space;
        shell_write(sh, e->text + e->at, n);
        e->at += n;
        if (e->at < e->len)
            return true;
    }
    heap_release(HEAP_SHELL, e);
    return false;
}

static void run_echo(shell_t *sh, int argc, char **argv) {
    bool newline;
    const int first = options_echo(argc, argv, &newline);
    if (first < 0) {
        shell_eprintf(sh, "echo: -e: unknown option\nusage: echo [-n] <text>\n");
        shell_job_misused(sh);
        return;
    }
    size_t len = newline;
    for (int i = first; i < argc; i++)
        len += strlen(argv[i]) + (i > first);
    if (len <= SHELL_LINE_MAX + 1) {        // what can be typed: at once
        for (int i = first; i < argc; i++) {
            if (i > first)
                shell_write(sh, " ", 1);
            shell_write(sh, argv[i], strlen(argv[i]));
        }
        if (newline)
            shell_write(sh, "\n", 1);
        return;
    }
    echo_t *e = heap_alloc(HEAP_SHELL, sizeof(*e) + len);
    if (!e) {
        shell_eprintf(sh, "echo: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    *e = (echo_t){.len = len};
    char *to = e->text;
    for (int i = first; i < argc; i++) {
        size_t n = strlen(argv[i]);
        memcpy(to, argv[i], n);
        to += n;
        if (i + 1 < argc || newline)
            *to++ = i + 1 < argc ? ' ' : '\n';
    }
    shell_run_job(sh, echo_step, e);
}

const shell_cmd_t info_commands[] = {
    {"echo", NULL, run_echo, NULL, 0},
    {"free", NULL, run_free, NULL, 0},
    {"uname", NULL, run_uname, NULL, 0},
    {"date", NULL, run_date, NULL, 0},
    {"sleep", NULL, run_sleep, NULL, 0},
#if SOS_HAVE_FILES
    {"df", NULL, run_df, NULL, SHELL_PATH | SHELL_GLOB},
#endif
    {0},
};
