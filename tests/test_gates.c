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
//   is_root / is_console             the predicates, for code with a message of its own
//   channel                          reads of `io->console`: the channel, not the user (the lock,
//                                    the log hold, the logout rule, the cron session name)
//
// The counts are of the calls in each file with the comments left out. The behaviour of the
// helpers themselves, and of the commands that can run on the host, is tested where they are
// (test_user_cmd.c, test_shell_line.c, test_sshd_*.c, test_cron.c, test_mail_cmd.c...).

#define _XOPEN_SOURCE 700      // nftw()

#include <ftw.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "test.h"

#define MAX_FILES 400

typedef struct {
    char path[200];
    unsigned require_root, require_console, is_root, is_console, channel;
} count_t;
static count_t found[MAX_FILES];
static unsigned n_found;

static unsigned count_in(const char *text, const char *needle) {
    unsigned n = 0;
    size_t len = strlen(needle);
    for (const char *p = text; (p = strstr(p, needle)); p += len)
        n++;
    return n;
}

// The file's text without its comments and string literals.
static char *code_of(const char *path) {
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
        } else if (in[i] == '"') {
            out[o++] = in[i++];
            while (i < (size_t)size && in[i] != '"') {
                if (in[i] == '\\')
                    i++;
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
    size_t len = strlen(path);
    if (type != FTW_F || len < 3 || strcmp(path + len - 2, ".c") || strstr(path, "/pico-sshd/") ||
        strstr(path, "/patches/") || n_found >= MAX_FILES)
        return 0;
    char *code = code_of(path);
    if (!code)
        return 0;
    count_t c = {{0}, count_in(code, "shell_require_root("), count_in(code, "shell_require_console("),
                 count_in(code, "shell_is_root("), count_in(code, "shell_is_console("),
                 count_in(code, "io->console") + count_in(code, ".console = ")};
    free(code);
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
    // shell.c: root gates (config, log, load, health, temp, mem test, crash...) and the
    // console's own (§8.2: setup, config reset, passwd, rootsecret forget and burn, poweroff
    // --halt: 3 require_console, 5 is_console with the help text and Tab's lines for them).
    {"shell/shell.c", 7, 3, 4, 5, 1},
    {"shell/shell_core.c", 0, 0, 0, 0, 3},         // the lock, logout with jobs, bind
    {"shell/console_hold.c", 0, 0, 0, 0, 1},       // the lock's own shell is the console's
    {"shell/pin_cmd.c", 0, 0, 1, 0, 0},
    {"main.c", 0, 0, 0, 0, 1},                     // the console's channel
    // Other root gates: what changes the configuration or the card.
    {"ssh/ssh_cmd.c", 3, 0, 0, 0, 0},              // user and key add and del
    {"net/wifi_cmd.c", 12, 0, 0, 0, 0},
    {"time/time_cmd.c", 8, 0, 2, 0, 0},
    {"time/tzzone.c", 2, 0, 2, 0, 0},
    {"cron/cron.c", 1, 0, 0, 0, 1},                // cron edits; its own channel is not the console
    {"files/sdcard.c", 3, 0, 10, 0, 0},
    {"fs/fat/dirtable_board.c", 0, 0, 1, 0, 0},
    {"fs/fat/fsops.c", 0, 0, 1, 0, 0},
    {"mail/mail_cmd.c", 0, 0, 3, 0, 0},
    {"man/man.c", 0, 0, 3, 0, 0},
    {"tls/certadd.c", 0, 0, 1, 0, 0},
    {"tls/certstore.c", 0, 0, 1, 0, 0},
    {"core/psramtest_board.c", 0, 0, 1, 0, 0},
    // The file layer reads the channel (shell_is_console(), not root: step 3 changes that).
    {"files/files.c", 0, 0, 0, 1, 0},
    // Channels: not the user.
    {"cron/cron_board.c", 0, 0, 0, 0, 1},          // the session name
    {"edit/fsterm.c", 0, 0, 0, 0, 3},              // the log hold
    {"ssh/detach.c", 0, 0, 0, 0, 1},               // a detached shell's channel is no console
    {"ssh/sshd.c", 0, 0, 1, 0, 1},                 // a session's channel; the detached commands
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

// The words marked SHELL_CONSOLE in the tables are exactly §8.2's list: setup, config reset,
// passwd, rootsecret forget and burn, poweroff --halt. Everything else that was console-only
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
        "{\"forget\", NULL, SHELL_CONSOLE}",
        "{\"burn\", (const shell_word_t[]){W(\"plan\"), W(\"rehearse\"), END}, SHELL_CONSOLE}",
        "{\"--halt\", NULL, SHELL_CONSOLE}",
        "{\"passwd\", run_passwd, NULL, NULL, SHELL_CONSOLE}",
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

int main(void) {
    RUN(every_rights_gate_is_accounted_for);
    RUN(the_console_only_words_are_the_ones_the_design_lists);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
