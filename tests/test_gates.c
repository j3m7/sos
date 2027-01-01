// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A tripwire over the sources for the rights gates (docs/design/users.md §6, §8). The command
// handlers (shell.c, sdcard.c, wifi_cmd.c...) need the board, so the host cannot run each one as
// the console, as a root shell over SSH and as an ordinary user. What it can do is make sure that
// no gate is added, moved or removed without this table changing, so that someone looks at which
// of the two rights it is (§8.2) and at what step 3 and 5 do with it:
//
//   require_root / require_console   the helpers (shell/rights.c): refuse and say so
//   is_root / is_console             the predicates, for code with a message of its own; is_root
//                                    counts shell_user_is_root() too, the rule they and the file
//                                    credential share (shell.h, users.md §7)
//   channel                          reads of `io->console`: the channel, not the user (the lock,
//                                    the log hold, the logout rule, the cron session name)
//
// The table words marked SHELL_ROOT and SHELL_CONSOLE are counted the same way, per file: the
// flag is the gate for Tab, help, scripts and cron (shell_sub_check_as()), whatever the handler
// checks itself.
//
// What this is not: it counts, it does not classify. A gate swapped for one of another kind in
// the same file with another swapped back, a test of shell_uid() written out by hand, or a gate in a
// header (shell.h's own predicates are the only ones) passes unseen. It makes whoever adds a
// gate come here; the review of which right it is stays a person's.
//
// The counts are of the calls in each file with the comments left out. The behaviour of the
// helpers themselves, and of the commands that can run on the host, is tested where they are
// (test_user_cmd.c, test_shell_line.c, test_sshd_*.c, test_cron.c...).

#define _XOPEN_SOURCE 700      // nftw()

#include <ctype.h>
#include <ftw.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "test.h"

// nftw()'s path buffer is the C library's: allocated and filled by code MSan doesn't instrument
// (and doesn't intercept), so it reads as uninitialised there (#1400).
#if defined(__has_feature)
#if __has_feature(memory_sanitizer)
#include <sanitizer/msan_interface.h>
#define UNPOISON_PATH(p) __msan_unpoison_string(p)
#endif
#endif
#ifndef UNPOISON_PATH
#define UNPOISON_PATH(p) ((void)0)
#endif

#define MAX_FILES 400

typedef struct {
    char path[200];
    unsigned require_root, require_console, is_root, is_console, channel;
} count_t;
static count_t found[MAX_FILES];
static unsigned n_found;

typedef struct {
    char path[200];
    unsigned flag_root, flag_console, rights;      // SHELL_ROOT, SHELL_CONSOLE, shell_rights()
} flags_t;
static flags_t flag_found[MAX_FILES];
static unsigned n_flagged;

static unsigned count_in(const char *text, const char *needle) {
    unsigned n = 0;
    size_t len = strlen(needle);
    for (const char *p = text; (p = strstr(p, needle)); p += len)
        n++;
    return n;
}

// The file's text without its comments and string literals.
static char *code_text(const char *path, bool keep_strings);
static char *code_of(const char *path) {
    return code_text(path, false);
}

// The same with the string literals kept (code_text(path, true)): to find a form by its words.
static char *code_text(const char *path, bool keep_strings) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *in = malloc((size_t)size + 1), *out = malloc((size_t)size + 1);
    if (!in || !out || fread(in, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        free(in);
        free(out);
        return NULL;
    }
    fclose(f);
    size_t o = 0;
    for (size_t i = 0; i < (size_t)size;) {
        if (in[i] == '/' && i + 1 < (size_t)size && in[i + 1] == '/') {
            while (i < (size_t)size && in[i] != '\n')
                i++;
        } else if (in[i] == '/' && i + 1 < (size_t)size && in[i + 1] == '*') {
            i += 2;
            while (i + 1 < (size_t)size && !(in[i] == '*' && in[i + 1] == '/'))
                i++;
            i += 2;
        } else if (in[i] == '\'') {              // a character: '"' opens no string
            out[o++] = in[i++];
            while (i < (size_t)size && in[i] != '\'') {
                if (in[i] == '\\')
                    i++;
                i++;
            }
            i++;
            out[o++] = '\'';
        } else if (in[i] == '"') {
            out[o++] = in[i++];
            while (i < (size_t)size && in[i] != '"') {
                if (in[i] == '\\') {
                    if (keep_strings)
                        out[o++] = in[i];
                    i++;
                }
                if (keep_strings)
                    out[o++] = in[i];
                i++;
            }
            i++;
            out[o++] = '"';
        } else {
            out[o++] = in[i++];
        }
    }
    out[o] = '\0';
    free(in);
    return out;
}

static int visit(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st;
    (void)ftw;
    UNPOISON_PATH(path);
    size_t len = strlen(path);
    if (type != FTW_F || len < 3 || strcmp(path + len - 2, ".c") || strstr(path, "/pico-sshd/") ||
        strstr(path, "/patches/") || n_found >= MAX_FILES)
        return 0;
    char *code = code_of(path);
    if (!code)
        return 0;
    count_t c = {{0}, count_in(code, "shell_require_root("), count_in(code, "shell_require_console("),
                 count_in(code, "shell_is_root(") + count_in(code, "shell_user_is_root("),
                 count_in(code, "shell_is_console("),
                 count_in(code, "io->console") + count_in(code, ".console = ")};
    flags_t g = {{0}, count_in(code, "SHELL_ROOT"), count_in(code, "SHELL_CONSOLE"),
                 count_in(code, "shell_rights(")};
    free(code);
    if ((g.flag_root || g.flag_console || g.rights) && n_flagged < MAX_FILES) {
        snprintf(g.path, sizeof(g.path), "%s", path + strlen(SRC_DIR) + 1);
        flag_found[n_flagged++] = g;
    }
    if (c.require_root || c.require_console || c.is_root || c.is_console || c.channel) {
        snprintf(c.path, sizeof(c.path), "%s", path + strlen(SRC_DIR) + 1);
        found[n_found++] = c;
    }
    return 0;
}

// file, require_root, require_console, is_root, is_console, channel
static const count_t expected[] = {
    // The helpers themselves.
    {"shell/rights.c", 1, 1, 1, 1, 0},
    {"shell/question.c", 0, 0, 1, 0, 1},           // names the console in "who has the question"; takes
                                                   // an idle question only between root shells
    {"shell/record.c", 0, 0, 3, 0, 1},             // "on the console" in the record of a change, "as root" when
                                                   // the login isn't; root's are never left out
    // shell.c: root gates (config, log, load, health, temp, mem test, crash...) and the
    // console's own (§8.2: setup, config reset, passwd, rootsecret forget and burn, poweroff
    // --halt, bootkey add and revoke, secure, and crash keymode in test builds: 5 require_console, 6 is_console with the help text and Tab's lines for them).
    {"shell/shell.c", 7, 5, 6, 6, 1},
    {"shell/shred_cmd.c", 1, 0, 0, 2, 0},          // any root; the console's password is checked its own way there
    {"shell/sudo.c", 0, 0, 1, 0, 0},               // a root login's `sudo` asks nothing
    {"shell/shell_core.c", 0, 0, 5, 0, 4},         // the prompt's # or >; whether a question is root's; what a pattern
                                                   // named is logged for a user's `sudo`, twice (a list's part too);
                                                   // `sudo <app>` says whose the app is; a root login's
                                                   // `sudo` outlives its connection; the lock, logout with jobs, what is typed behind a logout, bind
    {"shell/console_hold.c", 0, 0, 0, 0, 1},       // the lock's own shell is the console's
    {"shell/pin_cmd.c", 0, 0, 1, 1, 0},
    {"main.c", 0, 0, 0, 0, 1},                     // the console's channel
    // Other root gates: what changes the configuration or the card.
    {"ssh/ssh_cmd.c", 3, 0, 0, 0, 0},              // user and key add and del
    {"ssh/group_cmd.c", 2, 0, 0, 0, 0},            // group add and del, join and leave (groups.md §7)
    {"net/wifi_cmd.c", 14, 0, 1, 0, 0},            // is_root: `wifi connect` with a network of the board's own
    {"net/wifi_ap_cmd.c", 1, 1, 0, 0, 0},          // `wifi ap`: root; on, off and key: at the console too
    {"pkg/pkgcmd.c", 0, 0, 2, 0, 0},     // the system's area for root, else the user's own home; whose connection
    {"pkg/pkgpack.c", 0, 0, 2, 0, 0},    // where the installed cc is looked for: root has no own packages; root builds nothing
    {"pkg/pkgkeys.c", 0, 0, 1, 0, 0},    // `pkg key add` and `remove`; anyone may list
    {"shell/codecopy_cmd.c", 2, 0, 0, 0, 0},       // `progmem empty`, and `progmem flash on` and `off`
    {"shell/console_cmd.c", 1, 0, 1, 0, 0},        // `console uart on` and `off`; and help
    {"httpd/httpd_cmd.c", 1, 0, 2, 0, 0},          // `httpd start`, `stop`, `on`, `off` and `reload`; `check` of others' pages, and help
    {"net/fw_cmd.c", 1, 0, 1, 0, 0},               // every change to the filter; help
    {"net/route_cmd.c", 1, 0, 1, 0, 0},            // every change to the routes; help
    {"net/net_change.c", 0, 0, 0, 1, 1},           // both: the console can't be cut off; a change isn't piped
    {"net/wg_cmd.c", 4, 0, 1, 0, 0},               // `wg setup`, `import`, `key own`, and `wg on` and `off`; help
    {"time/time_cmd.c", 10, 0, 4, 0, 0},
    {"time/tzzone.c", 2, 0, 3, 0, 0},              // (one is whose connection it is)
    {"cron/cron.c", 1, 0, 12, 0, 1},               // `cron on` and `off`: root's; the rest are the caller's own entries
                                                   // (mine(): root's every entry, a user's theirs, the table's
                                                   // -u and stop, the credential of the run); the boot
                                                   // script above root's list; a root entry's program is
                                                   // looked at as root, whom it runs as; cron_restart_allowed():
                                                   // root (a root entry's runner is root's); its channel is not the console
    {"script/script_host.c", 0, 0, 5, 0, 0},             // whose a start without a shell is; `user del`
                                                   // never stops root's; root's schedule. Root's rights by the credential
    {"native/progrun.c", 0, 0, 1, 0, 0},               // what root's program runs is logged
    {"native/run_host.c", 0, 0, 2, 0, 0},              // `user del` never stops root's; whose connection
    // Whose connection it is (TLS_ROOT, tls/tls_admit.h): root's may be the one ordinary users leave. No command
    // is allowed or refused by it. Also in pkgcmd.c, tzzone.c, script_host.c, run_host.c, man.c and sshc_run.c.
    {"net/fetch.c", 0, 0, 1, 0, 0},
    {"net/http.c", 0, 0, 1, 0, 0},
    {"script/script_rights.c", 0, 0, 1, 0, 0},           // who may stop the script: its starter, root
    {"files/sdcard.c", 4, 0, 13, 0, 0},
    {"man/man.c", 0, 0, 4, 0, 0},                  // (one is whose connection it is)
    {"tls/certadd.c", 0, 0, 1, 0, 0},
    {"tls/certstore.c", 0, 0, 1, 0, 0},
    {"core/psramtest_board.c", 0, 0, 1, 0, 0},
    {"core/clocks_board.c", 4, 0, 0, 0, 0},
    // The file credential: files_cred() gives the user to files_cred_of(), which asks
    // shell_user_is_root(), the one rule, for shells and SFTP both; and files_note_change() records
    // only a root shell's change of a protected path.
    {"files/files.c", 0, 0, 3, 0, 0},
    {"files/rm.c", 0, 0, 1, 0, 0},                       // which home rm refuses: root's is /root; no right hangs on it
    {"files/untrusted_warn.c", 0, 0, 1, 0, 0},                // the warning is for a root shell only
    {"files/byname_fs.c", 0, 0, 1, 0, 0},                // root's run-by-name search has no home bin, only /var/bin
    {"shell/ps_cmd.c", 0, 0, 1, 0, 0},                   // whose a row is, in words; what is hidden, and who may `kill`, is script_may_control()'s
    {"ssh/sftp_fs.c", 0, 0, 2, 0, 0},              // a client's chown is root's (permissions.md §10); a root session's changes are recorded
    {"ssh/sshc_files.c", 0, 0, 1, 0, 0},           // the client's files: root's are in /var/conf/ssh, a user's at home
    // Channels: not the user.
    {"cron/cron_board.c", 0, 0, 1, 0, 1},          // the session name; whose a Lua task is
    {"edit/fsterm.c", 0, 0, 0, 0, 3},              // the log hold
    {"ssh/detach.c", 0, 0, 0, 0, 1},               // a detached shell's channel is no console
    {"ssh/sshc_run.c", 0, 0, 4, 1, 3},             // without a card only root on the console may connect out, and is asked each time; vt100; root may end another user's connection (ssh -O exit), whose shell is named by where it is; whose connection
    {"ssh/sshc_shell.c", 0, 0, 0, 0, 4},           // the terminal is asked its size (again after the lock), and put
                                                   // back when stopped
    {"ssh/sshd.c", 1, 0, 2, 0, 1},                 // logout <n>; a session's channel; detached commands; root's seat
};

static const count_t *expect_of(const char *path) {
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
        if (!strcmp(expected[i].path, path))
            return &expected[i];
    return NULL;
}

TEST(every_rights_gate_is_accounted_for) {
    CHECK(nftw(SRC_DIR, visit, 16, FTW_PHYS) == 0);
    for (unsigned i = 0; i < n_found; i++) {
        const count_t *c = &found[i], *e = expect_of(c->path);
        if (e && e->require_root == c->require_root && e->require_console == c->require_console &&
            e->is_root == c->is_root && e->is_console == c->is_console && e->channel == c->channel)
            continue;
        printf("    {\"%s\", %u, %u, %u, %u, %u},\n", c->path, c->require_root, c->require_console,
               c->is_root, c->is_console, c->channel);
        CHECK(false);                           // a gate was added, moved or removed here
    }
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
        bool seen = false;
        for (unsigned k = 0; k < n_found; k++)
            seen |= !strcmp(found[k].path, expected[i].path);
        CHECK(seen);                            // every row is still a file with gates
    }
}

// file, SHELL_ROOT, SHELL_CONSOLE, shell_rights()
static const flags_t expected_flags[] = {
    // The tables: the words of each command that only root, or only the console, gets.
    {"shell/shell.c", 53, 8, 0},                   // + `core1` and `sample` of the test builds; SHELL_CONSOLE: those of §8.2 that are words, named below
    {"net/wifi_cmd.c", 13, 0, 0},
    {"net/wifi_ap_cmd.c", 1, 4, 0},                // set; on, off, key and key new
    {"pkg/pkgcmd.c", 2, 0, 0},           // `pkg key add`, `remove`
    {"shell/console_cmd.c", 2, 0, 0},              // console uart on and off
    {"httpd/httpd_cmd.c", 5, 0, 0},                // httpd start, stop, on, off and reload
    {"net/fw_cmd.c", 8, 0, 0},                     // all but `fw` and `fw test`
    {"net/route_cmd.c", 4, 0, 0},                  // all but `route` and `route get`
    {"net/wg_cmd.c", 5, 0, 0},                     // wg setup, import, key own, on and off
    {"time/time_cmd.c", 8, 0, 0},
    {"cron/cron.c", 3, 0, 0},                      // `cron on` and `off`, and what a root entry's line may run
    {"ssh/ssh_cmd.c", 4, 0, 0},
    {"ssh/group_cmd.c", 4, 0, 0},                  // group add, del, join and leave
    {"files/modes.c", 1, 0, 0},                    // chown (permissions.md §3)
    {"tls/tls_cmd.c", 3, 0, 0},
    // The readers of the flags: Tab and help, and the check a script's or cron's line gets.
    {"shell/complete.c", 4, 3, 0},                  // + root's words after `sudo`
    {"shell/shell_core.c", 5, 8, 6},                // + shell_dispatch(), and the look at `a && b &` before it starts
};

TEST(every_flagged_word_is_accounted_for) {
    for (unsigned i = 0; i < n_flagged; i++) {
        const flags_t *c = &flag_found[i], *e = NULL;
        for (size_t k = 0; k < sizeof(expected_flags) / sizeof(expected_flags[0]); k++)
            if (!strcmp(expected_flags[k].path, c->path))
                e = &expected_flags[k];
        if (e && e->flag_root == c->flag_root && e->flag_console == c->flag_console &&
            e->rights == c->rights)
            continue;
        printf("    {\"%s\", %u, %u, %u},\n", c->path, c->flag_root, c->flag_console, c->rights);
        CHECK(false);                           // a word's flag was added, moved or removed here
    }
    for (size_t k = 0; k < sizeof(expected_flags) / sizeof(expected_flags[0]); k++) {
        bool seen = false;
        for (unsigned i = 0; i < n_flagged; i++)
            seen |= !strcmp(flag_found[i].path, expected_flags[k].path);
        CHECK(seen);                            // every row is still a file with flagged words
    }
}

// Everybody who asks whether this is the serial console, by name, and what a "no" does to a line that root's program runs
// there (docs/design/program-lines.md rule 4): shell_is_console() says no in it. REFUSES: the line can't do that.
// TELLS: nothing is allowed by it. Whoever adds one looks which it is: a right must go through this question, and the
// channel's own business mustn't (io->console, counted above).
TEST(who_asks_for_the_console) {
    typedef enum { REFUSES, TELLS } kind_t;
    static const struct {
        const char *file, *function;
        unsigned times;
        kind_t is;
    } want[] = {
        {"shell/shell.c", "into_key_mode", 1, REFUSES},          // bootkey add and revoke, secure
        {"shell/shell.c", "cmd_help", 3, TELLS},                 // what is offered
        {"shell/shell.c", "cmd_rootsecret_burn", 1, REFUSES},
        {"shell/shell.c", "cmd_rootsecret", 1, REFUSES},         // forget
        {"shell/shell.c", "cmd_config", 1, REFUSES},             // reset
        {"shell/shell.c", "cmd_passwd", 1, REFUSES},
        {"shell/shell.c", "cmd_setup", 1, REFUSES},
        {"shell/shell.c", "run_crash", 1, REFUSES},              // keymode, in test builds
        {"shell/shell.c", "run_poweroff", 1, REFUSES},           // --halt
        {"shell/shred_cmd.c", "on_password", 1, REFUSES},        // (a question: no such line comes here)
        {"shell/shred_cmd.c", "shred_command", 1, REFUSES},      // the limit of tries over SSH holds for it too
        {"shell/pin_cmd.c", "pin_command", 1, TELLS},            // who gives the pin back: not the console's then
        {"net/net_change.c", "net_change_who", 1, REFUSES},      // (and nothing whose output is kept changes the filter or the routes)
        {"net/wifi_ap_cmd.c", "wifi_ap_command", 1, REFUSES},    // on, off, key
        {"shell/rights.c", "shell_require_console", 1, REFUSES},
        {"ssh/sshc_run.c", "may_go_without_files", 1, REFUSES},  // without a card
    };
    unsigned named = 0, all = 0;
    for (unsigned i = 0; i < n_found; i++)
        all += found[i].is_console + found[i].require_console;
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        char path[300], head[80];
        snprintf(path, sizeof(path), "%s/%s", SRC_DIR, want[i].file);
        char *code = code_of(path);
        CHECK(code != NULL);
        if (!code)
            return;
        // The function's text: from the line that begins with something and has its name, up to the next "}" alone.
        snprintf(head, sizeof(head), "%s(", want[i].function);
        unsigned times = 0;
        for (char *line = strtok(code, "\n"), *in = NULL; line; line = strtok(NULL, "\n")) {
            if (line[0] > ' ' && line[0] != '#' && strstr(line, head) && line[strlen(line) - 1] == '{')
                in = line;
            else if (in && line[0] == '}')
                in = NULL;
            else if (in)
                times += count_in(line, "shell_is_console(") + count_in(line, "shell_require_console(");
        }
        CHECK_EQ(times, want[i].times);
        named += times;
        free(code);
    }
    CHECK_EQ(named + 1, all);                   // the helper's own definition counts itself once
}

// The words marked SHELL_CONSOLE in the tables are exactly §8.2's list: setup, config reset,
// passwd, rootsecret forget and burn, bootkey add and revoke, poweroff --halt. Everything else that was console-only
// is SHELL_ROOT.
TEST(the_console_only_words_are_the_ones_the_design_lists) {
    char path[300];
    snprintf(path, sizeof(path), "%s/shell/shell.c", SRC_DIR);
    char *code = code_of(path);
    CHECK(code != NULL);
    if (!code)
        return;
    static const char *const want[] = {
        "{\"reset\", NULL, SHELL_CONSOLE}",
        "{\"add\", NULL, SHELL_CONSOLE}",
        "{\"revoke\", (const shell_word_t[]){W(\"0\"), W(\"1\"), W(\"2\"), W(\"3\"), END}, SHELL_CONSOLE}",
        "{\"forget\", NULL, SHELL_CONSOLE}",
        "{\"burn\", (const shell_word_t[]){W(\"plan\"), W(\"rehearse\"), END}, SHELL_CONSOLE}",
        "{\"--halt\", NULL, SHELL_CONSOLE}",
        "{\"passwd\", run_passwd, NULL, NULL, SHELL_CONSOLE | SHELL_SAVES}",
        "{\"setup\", run_setup, NULL, NULL, SHELL_CONSOLE}",
    };
    // The code has its string literals emptied by code_of(): count the flag, and read the names
    // from the source itself.
    unsigned flagged = count_in(code, "SHELL_CONSOLE");
    free(code);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    char line[400];
    unsigned listed = 0, in_source = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "SHELL_CONSOLE") && !strstr(line, "//") && strstr(line, "{\""))
            in_source++;
        for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
            if (strstr(line, want[i]))
                listed++;
    }
    fclose(f);
    CHECK_EQ(listed, sizeof(want) / sizeof(want[0]));
    CHECK_EQ(in_source, sizeof(want) / sizeof(want[0]));
    CHECK(flagged >= sizeof(want) / sizeof(want[0]));
}

// §8's gates, pinned to the function (or the form) that holds them. The counts per file above
// would pass a gate swapped for another in the same file (`config reset` on the root helper and
// `glitch` on the console's), or one removed here and added there. For the files whose commands
// no host test runs (shell.c, sdcard.c, wifi_cmd.c, time_cmd.c, the PSRAM test command) every
// function holding a gate is listed with how many of each helper it holds, and
// a command with several forms in one function (`wifi`, `sd mount` and `sd unmount`) lists the
// form: the first helper after its words.
typedef struct {
    const char *file, *function;
    unsigned require_root, require_console, is_root, is_console;
} fn_gate_t;

static const char *const fn_files[] = {
    "shell/shell.c", "files/sdcard.c", "net/wifi_cmd.c", "time/time_cmd.c",
    "core/psramtest_board.c",
};

static const fn_gate_t fn_expected[] = {
    {"core/clocks_board.c", "clocks_command", 4, 0, 0, 0},
    {"core/psramtest_board.c", "psram_command", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_adopt", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_check", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_detect", 2, 0, 0, 0},
    {"files/sdcard.c", "cmd_fault", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_format", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_group", 1, 0, 0, 0},
    {"files/sdcard.c", "cmd_probe", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_rbench", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_scan", 0, 0, 1, 0},
    {"files/sdcard.c", "sdcard_clock_set", 1, 0, 0, 0},
    {"files/sdcard.c", "cmd_test", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_trim", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_bench", 0, 0, 1, 0},
    {"files/sdcard.c", "cmd_health", 0, 0, 1, 0},
    {"files/sdcard.c", "sdcard_command", 0, 0, 2, 0},
    {"net/wifi_cmd.c", "cmd_dns", 1, 0, 0, 0},
    {"net/wifi_cmd.c", "cmd_ip", 1, 0, 0, 0},
    {"net/wifi_cmd.c", "wifi_command", 12, 0, 1, 0},
    {"shell/shell.c", "into_key_mode", 0, 1, 0, 0},
    {"shell/shell.c", "cmd_config", 0, 1, 0, 0},
    {"shell/shell.c", "cmd_dmesg", 0, 0, 1, 0},
    {"shell/shell.c", "cmd_glitch", 1, 0, 0, 0},
    {"shell/shell.c", "cmd_health", 0, 0, 1, 0},
    {"shell/shell.c", "cmd_help", 0, 0, 1, 3},
    {"shell/shell.c", "cmd_log", 1, 0, 0, 0},
    {"shell/shell.c", "cmd_log_rotate", 1, 0, 0, 0},
    {"shell/shell.c", "cmd_mem_test", 1, 0, 0, 0},
    {"shell/shell.c", "cmd_passwd", 0, 0, 0, 1},
    {"shell/shell.c", "cmd_rootsecret", 0, 0, 0, 1},
    {"shell/shell.c", "cmd_rootsecret_burn", 0, 1, 0, 0},
    {"shell/shell.c", "cmd_setup", 0, 1, 0, 0},
    {"shell/shell.c", "cmd_temp_cal", 1, 0, 0, 0},
    {"shell/shell.c", "run_crash", 1, 1, 0, 0},
    {"shell/shell.c", "run_load", 0, 0, 1, 0},
    {"shell/shell.c", "restart_allowed", 0, 0, 1, 0},     // reboot, poweroff: root (a root entry's runner is)
    {"shell/shell.c", "run_hostname", 1, 0, 0, 0},
    {"shell/shell.c", "run_poweroff", 0, 0, 0, 1},
    {"shell/shell.c", "tab_health_names", 0, 0, 1, 0},
    {"time/time_cmd.c", "cmd_time_auto", 1, 0, 0, 0},
    {"time/time_cmd.c", "cmd_time_cal", 1, 0, 0, 0},
    {"time/time_cmd.c", "cmd_time_floor", 1, 0, 0, 0},
    {"time/time_cmd.c", "cmd_time_load", 1, 0, 0, 0},
    {"time/time_cmd.c", "cmd_time_rtc_set", 1, 0, 0, 0},
    {"time/time_cmd.c", "cmd_time_server", 1, 0, 0, 0},
    {"time/time_cmd.c", "cmd_time_set", 1, 0, 0, 0},
    {"time/time_cmd.c", "nts_command", 2, 0, 1, 0},
    {"time/time_cmd.c", "tab_nts_hosts", 0, 0, 1, 0},
    {"time/time_cmd.c", "tab_time_server", 0, 0, 1, 0},
    {"time/time_cmd.c", "timectl_command", 1, 0, 1, 0},
};

typedef struct {
    const char *file, *anchor, *helper;
} form_gate_t;

static const form_gate_t form_expected[] = {
    {"net/wifi_cmd.c", "!strcmp(args, \"set\")", "shell_require_root("},
    {"net/wifi_cmd.c", "!strcmp(args, \"add\")", "shell_require_root("},
    {"net/wifi_cmd.c", "!strncmp(args, \"remove \", 7)", "shell_require_root("},
    {"net/wifi_cmd.c", "!strncmp(args, \"prefer \", 7)", "shell_require_root("},
    {"net/wifi_cmd.c", "!strcmp(args, \"connect\")", "shell_require_root("},
    {"net/wifi_cmd.c", "!strcmp(args, \"keepalive on\")", "shell_require_root("},
    {"net/wifi_cmd.c", "!strcmp(args, \"fault drop\")", "shell_require_root("},
    {"net/wifi_cmd.c", "!strncmp(args, \"iovar \", 6)", "shell_require_root("},
    {"net/wifi_cmd.c", "!strncmp(args, \"country \", 8)", "shell_require_root("},
    {"net/wifi_cmd.c", "!strcmp(args, \"power on\")", "shell_require_root("},
    {"net/wifi_cmd.c", "!strncmp(args, \"retries \", 8)", "shell_require_root("},
    {"files/sdcard.c", "!strcmp(sub, \"mount\")", "shell_is_root("},
    {"files/sdcard.c", "!strcmp(sub, \"unmount\")", "shell_is_root("},
};

// The name of the function whose body opens at code[open] ('{' at depth 0), or NULL for a data
// initialiser, a struct or a typedef.
static bool fn_name_of(const char *code, size_t decl, size_t open, char *name, size_t size) {
    for (size_t i = decl; i < open; i++) {
        if (code[i] == '=')
            return false;
        if (code[i] != '(')
            continue;
        size_t e = i;
        while (e > decl && (code[e - 1] == ' ' || code[e - 1] == '\n'))
            e--;
        size_t b = e;
        while (b > decl && (isalnum((unsigned char)code[b - 1]) || code[b - 1] == '_'))
            b--;
        if (b == e || (e - b == 13 && !strncmp(code + b, "__attribute__", 13)))
            continue;
        snprintf(name, size, "%.*s", (int)(e - b), code + b);
        return true;
    }
    return false;
}

static unsigned fn_scan(const char *rel, fn_gate_t *out, unsigned max) {
    char path[300];
    snprintf(path, sizeof(path), "%s/%s", SRC_DIR, rel);
    char *code = code_of(path);
    if (!code)
        return 0;
    static char names[400][64];
    unsigned n = 0;
    int depth = 0;
    size_t decl = 0, start = 0;
    bool fn = false;
    char name[64] = "";
    for (size_t i = 0; code[i]; i++) {
        if (code[i] == '{') {
            if (depth == 0) {
                fn = fn_name_of(code, decl, i, name, sizeof(name));
                start = i;
            }
            depth++;
        } else if (code[i] == '}') {
            if (--depth == 0 && fn && n < max) {
                char *body = strndup(code + start, i - start);
                fn_gate_t g = {rel, NULL, count_in(body, "shell_require_root("),
                               count_in(body, "shell_require_console("),
                               count_in(body, "shell_is_root(") + count_in(body, "shell_user_is_root("),
                               count_in(body, "shell_is_console(")};
                free(body);
                if (g.require_root || g.require_console || g.is_root || g.is_console) {
                    snprintf(names[n], sizeof(names[n]), "%s", name);
                    g.function = names[n];
                    out[n++] = g;
                }
                decl = i + 1;
                fn = false;
            } else if (depth == 0) {
                decl = i + 1;
            }
        } else if (code[i] == ';' && depth == 0) {
            decl = i + 1;
        }
    }
    free(code);
    return n;
}

// Every function that saves a setting (core/settings.h), and what refuses its
// command while nothing can be saved, as with new firmware on trial (docs/design/ota.md §6). A
// command that asks for something first, or that does more than save, needs the flag SHELL_SAVES:
// the shell then refuses it before it starts. For the others the save itself is enough, and why is
// said here.
#define FLAGGED NULL
#define ASKS "the command asks itself first (shell_refused_on_trial()), and saves before it does the rest"
#define ONLY_SAVES "it saves first, and does the rest only if that went well"
#define TAKES_AWAY "it holds until the restart even if it isn't saved"
typedef struct {
    const char *file, *function, *why;
} saver_t;
static const saver_t savers[] = {
    {"core/clocks_board.c", "give_up", "no command: the board runs on if it isn't saved"},
    {"core/clocks_board.c", "clocks_boot", "no command: without it no trial of a clock begins"},
    {"core/clocks_board.c", "clocks_poll", "no command: without it the next boot runs at 150 MHz"},
    {"core/clocks_board.c", "clocks_reboot", "a restart goes on without it"},
    {"core/clocks_board.c", "set_sys", ONLY_SAVES},
    {"core/clocks_board.c", "set_default", ONLY_SAVES},
    {"core/clocks_board.c", "clocks_command", ONLY_SAVES},
    {"core/psramtest_board.c", "m3_op", "a test command, which measures the save"},
    {"cron/cron_board.c", "cron_port_set_off", ONLY_SAVES},
    {"files/cardkey.c", "cardkey_ensure", "sd format asks before its question if there is no owner secret"},
    {"files/cardkey.c", "cardkey_owner_ready", "sd format, as above; sd adopt goes on without it"},
    {"files/sdcard.c", "sdcard_clock_set", ONLY_SAVES},
    {"files/sdcard.c", "cmd_detect", ONLY_SAVES},
    {"files/sdcard.c", "cmd_group", ONLY_SAVES},
    {"httpd/httpd.c", "httpd_set_at_boot", "httpd on saves first; httpd off stops the server either way"},
    {"net/fw_cmd.c", "save", "its callers use the rules only if that went well; a trial isn't begun if it can't be saved"},
    {"net/fw_cmd.c", "replace", "fw reset, over a damaged record: the same"},
    {"net/route_cmd.c", "save", "its callers use the routes only if that went well; a trial isn't begun if it can't be saved"},
    {"net/wg.c", "wg_save_private", "wg setup is flagged"},
    {"net/wg.c", "wg_save", "wg setup is flagged; wg import, key own and on save first; wg off stops the tunnel either way"},
    {"net/wifi.c", "key_refused", "no command: a key the access point refused is taken away; " TAKES_AWAY},
    {"net/wifi.c", "psk_advance", "no command: a network's key, worked out after a connection and only if it can be saved; a refusal leaves all as it was"},
    {"net/wifi.c", "save_wpa3", "no command: that a network was joined with WPA3; a refusal leaves all as it was, and the next connection tries again"},
    {"net/wifi_ap_cmd.c", "save_all", ASKS},
    {"net/wifi_ap_cmd.c", "turn_off", ASKS},
    {"net/wifi_ap_cmd.c", "set", ASKS},
    {"net/wifi_ap_cmd.c", "new_key", ASKS},
    {"net/wifi_cmd.c", "cmd_dns", ONLY_SAVES},
    {"net/wifi_cmd.c", "cmd_ip", ONLY_SAVES},
    {"net/wifi_cmd.c", "on_wifi_password", FLAGGED},
    {"net/wifi_cmd.c", "wifi_command", ONLY_SAVES},
    {"net/wifi_cmd.c", "mac_set", ONLY_SAVES},
    {"shell/console_cmd.c", "set_uart", ONLY_SAVES},
    {"shell/codecopy_cmd.c", "codecopy_cmd_switch", ONLY_SAVES},
    {"shell/shell.c", "cmd_temp_cal", ONLY_SAVES},
    {"shell/shell.c", "cmd_log_rotate", ONLY_SAVES},
    {"shell/shell.c", "cmd_glitch", "it saves first; glitch off holds until the restart"},
    {"shell/shell.c", "setup_finish", "cmd_setup() asks itself: a board's first use has no command"},
    {"shell/shell.c", "on_new_password_again", FLAGGED},
    {"shell/shell.c", "run_hostname", ONLY_SAVES},
    {"ssh/hostkey.c", "hostkey_get", "no command: without it there is no SSH server"},
    {"ssh/group_cmd.c", "group_add", FLAGGED},
    {"ssh/group_cmd.c", "group_del", ONLY_SAVES},
    {"ssh/group_cmd.c", "group_change", "group join saves first; group leave holds until the restart"},
    {"ssh/ssh_cmd.c", "user_add", FLAGGED},
    {"ssh/ssh_cmd.c", "user_del", FLAGGED},
    {"ssh/ssh_cmd.c", "key_add_line", FLAGGED},
    {"ssh/ssh_cmd.c", "key_del", TAKES_AWAY},
    {"time/time_cmd.c", "cmd_time_auto", ONLY_SAVES},
    {"time/time_cmd.c", "cmd_time_cal", ONLY_SAVES},
    {"time/time_cmd.c", "cmd_time_server", ONLY_SAVES},
    {"time/tzzone.c", "set", ONLY_SAVES},
    {"time/tzzone.c", "clear", ONLY_SAVES},
    {"tls/certadd.c", "add_root", FLAGGED},
    {"tls/certstore.c", "certstore_pin", "its callers are tls roots add and approve, both flagged"},
    {"tls/certstore.c", "on_approve", FLAGGED},
    {"tls/certstore.c", "certstore_command", TAKES_AWAY},
};
#define SAVERS (sizeof(savers) / sizeof(savers[0]))
static bool saver_seen[SAVERS];
static unsigned saves_flags;            // SHELL_SAVES in the tables

static void saver_found(const char *file, const char *function) {
    for (size_t i = 0; i < SAVERS; i++)
        if (!strcmp(savers[i].file, file) && !strcmp(savers[i].function, function)) {
            saver_seen[i] = true;
            return;
        }
    printf("    {\"%s\", \"%s\", ...},\n", file, function);
    CHECK(!"a function that saves isn't listed: does its command need SHELL_SAVES?");
}

static int visit_savers(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st;
    (void)ftw;
    UNPOISON_PATH(path);
    size_t len = strlen(path);
    const char *rel = path + strlen(SRC_DIR) + 1;
    if (type != FTW_F || len < 2 || strcmp(path + len - 2, ".c") ||
        !strcmp(rel, "core/settings.c"))
        return 0;
    static const char *const calls[] = {
        "settings_change(", "settings_set(", "settings_set_array(", "settings_set_bytes(",
        "settings_take_away(", "settings_make_owner(", "certstore_pin(",
        "settings_identity_change(", "settings_network_change(", "settings_network_replace(",
        "settings_console_set_password(", "settings_save_again(",
    };
    char *code = code_of(path);
    CHECK(code != NULL);
    if (!code)
        return 0;
    if (strcmp(rel, "shell/shell_core.c"))
        saves_flags += count_in(code, "SHELL_SAVES");
    int depth = 0;
    size_t decl = 0, start = 0;
    char name[64] = "";
    for (size_t i = 0; code[i]; i++) {
        if (code[i] == '{' && depth++ == 0) {
            if (!fn_name_of(code, decl, i, name, sizeof(name)))
                name[0] = '\0';
            start = i;
        } else if (code[i] == '}' && depth && --depth == 0) {
            code[i] = '\0';
            unsigned n = 0;
            for (size_t k = 0; k < sizeof(calls) / sizeof(calls[0]); k++)
                n += count_in(code + start, calls[k]);
            if (n && name[0])
                saver_found(rel, name);
            decl = i + 1;
        } else if (code[i] == ';' && !depth) {
            decl = i + 1;
        }
    }
    free(code);
    return 0;
}

TEST(every_saving_command_is_flagged_or_says_why_not) {
    CHECK(nftw(SRC_DIR, visit_savers, 16, FTW_PHYS) == 0);
    for (size_t i = 0; i < SAVERS; i++) {
        if (!saver_seen[i])
            printf("    %s: %s() saves nothing\n", savers[i].file, savers[i].function);
        CHECK(saver_seen[i]);
    }
    // The words that carry the flag, each in its table.
    static const struct { const char *file, *entry; } words[] = {
        {"net/wifi_cmd.c", "{\"set\", NULL, SHELL_ROOT | SHELL_SAVES}"},
        {"net/wifi_cmd.c", "{\"add\", NULL, SHELL_ROOT | SHELL_SAVES}"},
        {"shell/shell.c", "{\"passwd\", run_passwd, NULL, NULL, SHELL_CONSOLE | SHELL_SAVES}"},
        {"ssh/group_cmd.c", "{\"add\", NULL, SHELL_ROOT | SHELL_SAVES}"},
        {"ssh/ssh_cmd.c", "{\"add\", NULL, SHELL_ROOT | SHELL_SAVES}"},
        {"ssh/ssh_cmd.c", "{\"del\", SHELL_VALUES_OF(other_users), SHELL_ROOT | SHELL_SAVES}"},
        {"ssh/ssh_cmd.c", "{\"add\", SHELL_VALUES_OF(user_name_values), SHELL_ROOT | SHELL_SAVES}"},
        {"tls/tls_cmd.c", "{\"add\", NULL, SHELL_ROOT | SHELL_SAVES}"},
        {"tls/tls_cmd.c", "{\"approve\", NULL, SHELL_ROOT | SHELL_SAVES}"},
        {"net/wg_cmd.c", "{\"setup\", NULL, SHELL_ROOT | SHELL_SAVES}"},
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", SRC_DIR, words[i].file);
        char *code = code_text(path, true);
        CHECK(code && count_in(code, words[i].entry) == 1);
        free(code);
    }
    CHECK_EQ(saves_flags, sizeof(words) / sizeof(words[0]));
}

// Who writes flash. The settings' six sectors are core/settings.c's alone: only it asks where they are,
// and core/shred_board.c, which erases them.
static const char *const flash_writers[] = {
    "core/codeflash.c", "core/failflash.c", "core/flashop.c", "core/flashslot.c", "core/history_board.c",
    "core/rootflash.c", "core/settings.c", "core/shred_board.c", "core/updrun.c",
    "shell/update_install.c",
};

static int visit_flash(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st;
    (void)ftw;
    UNPOISON_PATH(path);
    size_t len = strlen(path);
    const char *rel = path + strlen(SRC_DIR) + 1;
    if (type != FTW_F || len < 2 || strcmp(path + len - 2, ".c"))
        return 0;
    char *code = code_of(path);
    CHECK(code != NULL);
    if (!code)
        return 0;
    bool known = false;
    for (size_t i = 0; i < sizeof(flash_writers) / sizeof(flash_writers[0]); i++)
        known |= !strcmp(flash_writers[i], rel);
    bool writes = count_in(code, "flash_range_erase(") || count_in(code, "flash_range_program(") ||
                  count_in(code, "flashslot_write(");
    bool names = count_in(code, "SECTOR_FROM_END(") || count_in(code, "FLASHOP_CONFIG");
    bool may = !strcmp(rel, "core/settings.c") || !strcmp(rel, "core/shred_board.c");
    if (known != writes || names != may)
        printf("    %s writes flash, or names the settings' sectors\n", rel);
    CHECK_EQ(known, writes);
    CHECK_EQ(names, may);
    free(code);
    return 0;
}

TEST(only_the_settings_write_their_sectors) {
    CHECK(nftw(SRC_DIR, visit_flash, 16, FTW_PHYS) == 0);
}

TEST(every_gate_is_in_the_function_that_should_hold_it) {
    static fn_gate_t got[400];
    for (size_t f = 0; f < sizeof(fn_files) / sizeof(fn_files[0]); f++) {
        unsigned n = fn_scan(fn_files[f], got, 400);
        for (unsigned i = 0; i < n; i++) {
            bool ok = false;
            for (size_t k = 0; k < sizeof(fn_expected) / sizeof(fn_expected[0]) && !ok; k++) {
                const fn_gate_t *e = &fn_expected[k];
                ok = !strcmp(e->file, got[i].file) && !strcmp(e->function, got[i].function) &&
                     e->require_root == got[i].require_root &&
                     e->require_console == got[i].require_console &&
                     e->is_root == got[i].is_root && e->is_console == got[i].is_console;
            }
            if (!ok)
                printf("    {\"%s\", \"%s\", %u, %u, %u, %u},\n", got[i].file, got[i].function,
                       got[i].require_root, got[i].require_console, got[i].is_root,
                       got[i].is_console);
            CHECK(ok);                  // a gate was added, moved, swapped or removed in this function
        }
        for (size_t k = 0; k < sizeof(fn_expected) / sizeof(fn_expected[0]); k++) {
            if (strcmp(fn_expected[k].file, fn_files[f]))
                continue;
            bool seen = false;
            for (unsigned i = 0; i < n; i++)
                seen |= !strcmp(fn_expected[k].function, got[i].function);
            if (!seen)
                printf("%s: %s no longer holds a gate\n", fn_expected[k].file, fn_expected[k].function);
            CHECK(seen);
        }
    }
}

TEST(every_form_has_its_gate_right_after_its_words) {
    for (size_t k = 0; k < sizeof(form_expected) / sizeof(form_expected[0]); k++) {
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", SRC_DIR, form_expected[k].file);
        char *code = code_text(path, true);
        CHECK(code != NULL);
        if (!code)
            continue;
        const char *at = strstr(code, form_expected[k].anchor);
        CHECK(at != NULL);
        if (at) {
            static const char *const helpers[] = {"shell_require_root(", "shell_require_console(",
                                                  "shell_is_root(", "shell_user_is_root(",
                                                  "shell_is_console("};
            const char *first = NULL;
            for (size_t h = 0; h < sizeof(helpers) / sizeof(helpers[0]); h++) {
                const char *p = strstr(at, helpers[h]);
                if (p && (!first || p < first))
                    first = p;
            }
            bool ok = first && first - at < 400 && !strncmp(first, form_expected[k].helper,
                                                           strlen(form_expected[k].helper));
            if (!ok)
                printf("%s: the first gate after %s is not %s\n", form_expected[k].file,
                       form_expected[k].anchor, form_expected[k].helper);
            CHECK(ok);
        }
        free(code);
    }
}

// The root actions of the files no host test runs that change or start something are recorded
// (users.md §8.4): the record is written where the action is accepted, before the action itself,
// so that one that gets stuck or reboots the board has left its line. {file, the record's text, the
// call that starts the action}: the text must come before the call, within a screenful.
typedef struct {
    const char *file, *record, *action;
} record_row_t;

static const record_row_t record_expected[] = {
    {"shell/health_job.c", "health: %s asked", "shell_run_job(sh, step, (void *)(uintptr_t)health_job_id())"},
    {"shell/shell.c", "log: rotation asked", "logfile_rotate()"},
    {"files/sdcard.c", "sd: format started", "show_new_key(sh)"},
    {"files/sdcard.c", "sd: test asked", "test_run(sh, (uint32_t)blocks"},
    {"files/sdcard.c", "sd: scan asked", "sd_scan_command(sh"},
    {"files/sdcard.c", "sd: probe asked", "sd_probe_command(sh"},
    {"files/sdcard.c", "sd: trim asked", "sd_trim_command(sh"},
    {"files/sdcard.c", "sd: bench asked", "sd_bench_command(sh"},
    {"files/sdcard.c", "sd: rbench asked", "rbench_dir(sh, arg2)"},
    {"net/wifi_cmd.c", "wifi: connect asked", "wifi_reconnect();"},
    {"net/wifi_cmd.c", "wifi: iovar", "wifi_iovar_set(name, v)"},
    {"time/time_cmd.c", "nts: key exchange with", "nts_ke_start("},
};

TEST(every_root_action_is_recorded_before_it_starts) {
    for (size_t k = 0; k < sizeof(record_expected) / sizeof(record_expected[0]); k++) {
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", SRC_DIR, record_expected[k].file);
        char *code = code_text(path, true);
        CHECK(code != NULL);
        if (!code)
            continue;
        // Some use of the call has the record in the screenful before it.
        bool ok = false;
        for (const char *act = strstr(code, record_expected[k].action); act && !ok;
             act = strstr(act + 1, record_expected[k].action)) {
            size_t back = (size_t)(act - code) < 700 ? (size_t)(act - code) : 700;
            char *window = strndup(act - back, back);
            ok = strstr(window, record_expected[k].record) != NULL;
            free(window);
        }
        if (!ok)
            printf("%s: \"%s\" is not recorded before %s\n", record_expected[k].file,
                   record_expected[k].record, record_expected[k].action);
        CHECK(ok);
        free(code);
    }
}

// §12's table of forms against §8.1 and §8.2: what each form of the gated commands is for the
// three actors (the console, root over SSH, an ordinary user), as the manual pages mark it.
// "console" is §8.2's list; "root" is §8.1's (a root shell on either channel; nobody else);
// "change" is a command whose value anyone sees and root changes; "any" is open to every shell.
// The marks are what `help`, the lint and docs/commands.md show, and the words in the source
// tables are tested against §8.2 above, so this makes a form that moves between the lists fail
// here, in the one place that holds the design's two lists next to each other.
typedef struct {
    const char *page, *form, *class_;
} form_t;

static bool synopsis_class(const char *page, const char *form, char *class_, size_t size) {
    char path[300];
    snprintf(path, sizeof(path), "%s/%s.txt", MAN_DIR, page);
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    char line[300];
    bool in = false, hit = false;
    size_t flen = strlen(form);
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "SYNOPSIS", 8)) {
            in = true;
            continue;
        }
        if (line[0] >= 'A' && line[0] <= 'Z')
            in = false;
        if (!in)
            continue;
        const char *t = line + strspn(line, " ");
        if (strncmp(t, form, flen) || (t[flen] != ' ' && t[flen] != '\n' && t[flen] != '\0'))
            continue;
        snprintf(class_, size, "%s", strstr(t, "(console only)") ? "console" :
                                     strstr(t, "(change: root)") ? "change" :
                                     strstr(t, "(root)")         ? "root" : "any");
        hit = true;
        break;
    }
    fclose(f);
    return hit;
}

TEST(the_forms_of_the_design_lists_carry_the_marks_they_should) {
    static const form_t forms[] = {
        // §8.2: stays on the console, root or not
        {"setup", "setup", "console"}, {"config", "config reset", "console"},
        {"passwd", "passwd", "console"}, {"rootsecret", "rootsecret forget", "console"},
        {"poweroff", "poweroff --halt", "console"}, {"wifi", "wifi ap on", "console"},
        // §8.1: the Wi-Fi and network settings
        {"wifi", "wifi set", "root"}, {"wifi", "wifi country", "root"},
        {"wifi", "wifi power", "change"}, {"wifi", "wifi keepalive", "root"},
        {"wifi", "wifi retries", "change"}, {"wifi", "wifi mac", "change"}, {"wifi", "wifi scan", "any"},
        {"net", "net dns", "change"}, {"net", "net ip", "change"},
        // the trusted roots
        {"tls", "tls roots add", "root"}, {"tls", "tls roots approve", "root"},
        {"tls", "tls roots forget", "root"}, {"tls", "tls roots", "any"},
        // the clock and time zone settings
        {"timectl", "timectl sync sntp", "root"}, {"timectl", "timectl set", "root"},
        {"timectl", "timectl floor reset", "root"}, {"timectl", "timectl floor", "any"},
        {"timectl", "timectl auto", "change"}, {"timectl", "timectl cal", "change"},
        {"timectl", "timectl server", "change"}, {"timectl", "timectl zone", "change"},
        {"timectl", "timectl zone install --from", "root"},
        {"timectl", "timectl zone list", "any"}, {"timectl", "timectl sync", "any"},
        {"timectl", "timectl zone install", "any"}, {"nts", "nts ke <host>", "root"}, {"nts", "nts query", "root"},
        // users and keys, the hostname, scheduled tasks
        {"user", "user add", "root"}, {"user", "user del", "root"}, {"user", "user list", "any"},
        {"key", "key add", "root"}, {"key", "key del", "root"}, {"key", "key list", "any"},
        {"hostname", "hostname <name>", "root"},
        {"cron", "cron add", "any"}, {"cron", "cron del", "any"}, {"cron", "cron run", "any"},
        {"cron", "cron enable", "any"}, {"cron", "cron on", "root"},
        {"cron", "cron status", "any"}, {"cron", "cron stop", "any"},
        // every `sd` command that changes or tests the card
        {"sd", "sd unmount", "root"}, {"sd", "sd mount", "root"}, {"sd", "sd check", "root"},
        {"sd", "sd check fix", "root"}, {"sd", "sd scan", "root"}, {"sd", "sd probe", "root"},
        {"sd", "sd trim", "root"}, {"sd", "sd bench", "root"}, {"sd", "sd health", "root"}, {"sd", "sd test", "root"},
        {"sd", "sd format", "root"}, {"sd", "sd group default", "root"},
        {"clocks", "clocks <name> <MHz>", "root"}, {"clocks", "clocks default", "root"},
        {"sd", "sd detect", "change"},
        // the log levels and rotation, the pins, the glitch detector, the calibrations
        {"log", "log console", "root"}, {"log", "log file", "root"}, {"log", "log rotate", "root"},
        {"log", "log rotate at", "root"}, {"pin", "pin", "root"}, {"pin", "pin <n> watch", "root"},
        {"glitch", "glitch on", "root"}, {"glitch", "glitch off", "root"},
        {"progmem", "progmem -v", "any"}, {"progmem", "progmem empty", "root"}, {"progmem", "progmem flash", "root"},
        {"temp", "temp cal", "change"},
        // reboot, poweroff and the log (permissions.md §10)
        {"reboot", "reboot", "root"}, {"poweroff", "poweroff", "root"},
        {"dmesg", "dmesg [-T] [-f <facility>]", "root"}, {"dmesg", "dmesg -w [-T] [-f <facility>]", "root"},
        // health run and full, the manual's installs
        {"health", "health run", "root"}, {"health", "health full", "root"},
        {"man", "man install [--clean] --from", "root"},
        // the test builds' commands that are in the pages
        {"crash", "crash fault", "root"},
    };
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        char got[16] = "";
        bool seen = synopsis_class(forms[i].page, forms[i].form, got, sizeof(got));
        if (!seen)
            printf("man/%s.txt: no SYNOPSIS form '%s'\n", forms[i].page, forms[i].form);
        CHECK(seen);
        if (seen && strcmp(got, forms[i].class_))
            printf("man/%s.txt: '%s' is marked %s, the design says %s\n", forms[i].page,
                   forms[i].form, got, forms[i].class_);
        CHECK(!seen || !strcmp(got, forms[i].class_));
    }
}

int main(void) {
    RUN(every_rights_gate_is_accounted_for);
    RUN(every_flagged_word_is_accounted_for);       // after the walk above
    RUN(the_console_only_words_are_the_ones_the_design_lists);
    RUN(who_asks_for_the_console);
    RUN(every_gate_is_in_the_function_that_should_hold_it);
          RUN(every_saving_command_is_flagged_or_says_why_not);
    RUN(only_the_settings_write_their_sectors);
    RUN(every_form_has_its_gate_right_after_its_words);
    RUN(every_root_action_is_recorded_before_it_starts);
    RUN(the_forms_of_the_design_lists_carry_the_marks_they_should);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
