// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ps` (src/shell/ps_cmd.c) over rows made up here: how a row looks, where it says a thing runs, and what of it whom is
// shown (docs/design/ps-kill.md §2, §4).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chat/chat.h"
#include "core/core1.h"
#include "core/parts.h"
#include "cron/cron.h"
#include "fs/fs.h"
#include "script/script_rights.h"
#include "shell/progmem_cmd.h"
#include "shell/ps_cmd.h"
#include "ssh/sshd.h"
#include "test.h"

static char out[2048], err[256];
static int failed;
static bool terminal, piped;
static unsigned columns;
static core1_row_t rows[3];
static unsigned n_rows;
static shell_t me, console, second, away, runner, unknown;

static void put(char *buf, size_t cap, const char *fmt, va_list ap) {
    size_t n = strlen(buf);
    vsnprintf(buf + n, cap - n, fmt, ap);
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    CHECK(sh == &me);
    va_list ap;
    va_start(ap, fmt);
    put(out, sizeof out, fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    put(err, sizeof err, fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *sh) { (void)sh; failed++; }
bool shell_has_terminal(shell_t *sh) { (void)sh; return terminal; }
bool shell_output_piped(const shell_t *sh) { (void)sh; return piped; }
unsigned shell_width(shell_t *sh) { (void)sh; return columns; }

bool core1_row(unsigned i, core1_row_t *r) {
    if (i < n_rows)
        *r = rows[i];
    return i < n_rows;
}
static unsigned looked[8], n_looked;
void core1_row_look(unsigned i) { looked[n_looked++ % 8] = i; rows[i].used_bytes += rows[i].looks ? 1000 * 1024 : 0; }
static unsigned held;
static bool no_memory;
void *heap_zalloc(heap_tag_t tag, size_t n) { (void)tag; return no_memory ? NULL : (held++, calloc(1, n)); }
void heap_release(heap_tag_t tag, void *p) { (void)tag; held -= p != NULL; free(p); }
static shell_job_fn job;
static void *job_arg;
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { CHECK(sh == &me && !job); job = step; job_arg = arg; }
bool script_may_control(const shell_t *sh, uint16_t starter) { return !sh->login_uid || sh->login_uid == starter; }
bool chat_slot(const shell_t *sh, unsigned *slot) {
    *slot = sh == &second ? 2 : 0;
    return sh == &second || sh == &console;
}
unsigned sshd_detached_number(const shell_t *sh) { return sh == &away ? 3 : 0; }
bool cron_is_runner(const shell_t *sh) { return sh == &runner; }
unsigned shell_job_number(const shell_t *sh, const void *line) { return line == &rows ? (sh == &second ? 1 : 2) : 0; }

static uint32_t killed[4];
static unsigned n_killed, n_jobs_killed;
static const char *goes_on;
const char *core1_kill(uint32_t id) {
    if (!goes_on)
        killed[n_killed++ % 4] = id;
    return goes_on;
}
void shell_kill_command(shell_t *sh, int argc, char **argv) {
    CHECK(argc == 2 && !strcmp(argv[0], "kill") && argv[1][0] == '%');
    CHECK(sh == &me && argc == 2 && argv[1][0] == '%');
    n_jobs_killed++;
}

enum { ALICE = 1000, BOB = 1001 };

static void row(uint32_t id, uint16_t uid, const char *user, const char *what) {
    core1_row_t *r = &rows[n_rows++];
    *r = (core1_row_t){.id = id, .uid = uid, .user = user, .shell = &console, .age_s = 3, .cpu_us = 2849999,
                       .mem_bytes = 2920 * 1024};
    snprintf(r->what, sizeof r->what, "%s", what);
}
static void fresh(uint16_t uid) {
    n_rows = 0;
    terminal = piped = false;
    columns = 80;
    me.login_uid = uid;
}
static const char *ps_word = "aux";
static void ps(int argc) {
    static char name[] = "ps", more[16], *argv[] = {name, more, NULL};
    snprintf(more, sizeof(more), "%s", ps_word);
    out[0] = err[0] = '\0';
    failed = 0;
    ps_command(&me, argc, argv);
}
// The steps of `ps`; `ends`: a row that is gone before its turn.
static void steps(bool cancel, int ends) {
    for (unsigned was = n_looked; job; was = n_looked) {
        if (ends >= 0 && (int)n_looked == ends)
            n_rows = (unsigned)ends;
        if (!job(&me, job_arg, cancel))
            job = NULL;
        CHECK(n_looked - was <= 1);     // one stack in a pass at most
    }
}

TEST(the_list_as_the_note_has_it) {
    fresh(ALICE);
    row(104, ALICE, "alice", "/var/bin/mail");
    rows[0].state = CORE1_ROW_WAITS;
    rows[0].age_s = 12 * 60 + 59;
    rows[0].cpu_us = 3199999;
    row(107, ALICE, "alice", "/var/bin/cc -c x.c");
    rows[1].shell = &second;
    rows[1].line = &rows;
    rows[1].mem_bytes = 2 * 1024 * 1024;
    ps(1);
    CHECK(!strcmp(out, " ID  USER   WHERE  STATE  AGE   CPU   MEMORY  WHAT\n"
                       "104  alice  0      waits  12m  3.1s  2920 KB  /var/bin/mail\n"
                       "107  alice  2 %1   runs    3s  2.8s     2 MB  /var/bin/cc -c x.c\n"));
    CHECK(!failed && !err[0]);
}

TEST(a_stack_in_psram_is_said_beside_the_memory) {
    fresh(ALICE);
    row(104, ALICE, "alice", "lua -e x");
    rows[0].mem_bytes = 2 * 1024 * 1024;
    rows[0].slow_stack = true;
    ps(1);
    CHECK(!strcmp(out, " ID  USER   WHERE  STATE  AGE   CPU           MEMORY  WHAT\n"
                       "104  alice  0      runs    3s  2.8s  2 MB slow stack  lua -e x\n"));
}

// "used of given" for who said what it uses; its stack is looked at first, one in each step, and only where there is one.
TEST(what_is_used) {
    fresh(BOB);
    row(104, ALICE, "alice", "/var/bin/mail");
    row(105, ALICE, "alice", "lua -e x");
    row(107, BOB, "bob", "/var/bin/cc");
    rows[0].mem_bytes = 4 * 1024 * 1024;
    rows[0].used_bytes = 100 * 1024;
    rows[0].looks = true;
    core1_row_name(&rows[0], 9, 13);
    core1_row_name(&rows[1], 0, 6);
    rows[1].mem_bytes = 2 * 1024 * 1024;
    rows[2].mem_bytes = 2920 * 1024;
    rows[2].used_bytes = 85 * 1024;
    n_looked = 0;
    ps(1);
    CHECK(job && !out[0]);
    steps(false, -1);
    CHECK(n_looked == 1 && looked[0] == 0 && !held);
    CHECK(!strcmp(out, " ID  USER   WHERE  STATE  AGE   CPU           MEMORY  WHAT\n"
                       "104  alice  0      runs    3s  2.8s    1.1 of 4.0 MB  mail\n"
                       "105  alice  0      runs    3s  2.8s             2 MB  lua -e\n"
                       "107  bob    0      runs    3s  2.8s  85 KB of 2.9 MB  /var/bin/cc\n"));
    ps(1);                                      // Ctrl-C
    steps(true, -1);
    CHECK(!out[0] && !held);
    rows[1].looks = rows[2].looks = true;       // two end before they are looked at
    n_looked = 0;
    ps(1);
    steps(false, 1);
    CHECK(n_looked == 1 && strstr(out, "mail") && !strstr(out, "cc") && !held);
    fresh(BOB);                                 // the first ends when it has been looked at: the one that moves up is not left out
    for (uint32_t i = 0; i < 3; i++) {
        row(104 + i, ALICE, "alice", "x");
        rows[i].mem_bytes = 4 << 20;
        rows[i].looks = true;
    }
    ps(1);
    CHECK(job(&me, job_arg, false) && rows[0].used_bytes);
    rows[0] = rows[1];
    rows[1] = rows[2];
    n_rows = 2;
    steps(false, -1);
    CHECK(rows[0].used_bytes && rows[1].used_bytes && !held);
    rows[1].id = 1;
    ps(1);                                      // it doesn't go on for ever when they never stop changing
    unsigned n = 0;
    for (; job && n < 100; n++) {
        rows[0].id++;
        rows[1].id++;
        if (!job(&me, job_arg, false))
            job = NULL;
    }
    CHECK(!job && n < 20 && !held);
    fresh(BOB);
    row(104, ALICE, "alice", "mail");
    rows[0].looks = true;
    no_memory = true;
    ps(1);
    CHECK(!job && strstr(out, "104"));
    no_memory = false;
}

TEST(sizes_to_two_digits) {
    static const struct { uint32_t used, given; const char *text; } S[] = {
        { 1, 1024, "1 of 1 KB" }, { 99 * 1024, 100 * 1024, "99 of 100 KB" }, { 474 * 1024, 995 * 1024, "470 KB of 1.0 MB" },
        { 994 * 1024, 1024 * 1024, "990 KB of 1.0 MB" }, { 1126400, 4 << 20, "1.1 of 4.0 MB" }, { 10200 * 1024, 16 << 20, "10 of 16 MB" },
        { 8 << 20, 8 << 20, "8.0 of 8.0 MB" }, { 0xffffffff, 0xffffffff, "4096 of 4096 MB" },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh(ALICE);
        row(104, ALICE, "alice", "x");
        rows[0].used_bytes = S[i].used;
        rows[0].mem_bytes = S[i].given;
        ps(1);
        if (!strstr(out, S[i].text))
            printf("%s", out);
        CHECK(strstr(out, S[i].text));
    }
}

TEST(nothing_runs_and_wrong_words) {
    fresh(ALICE);
    ps(1);
    CHECK(!strncmp(out, "nothing runs", 12) && !failed);
    static const char *const all[] = {"aux", "-ef", "-e", "-A", "ax", "-aux", "--"};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        ps_word = all[i];
        ps(2);
        CHECK(!strncmp(out, "nothing runs", 12) && !failed);
    }
    static const char *const no[] = {"-", "", "-ep", "104"};
    for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        ps_word = no[i];
        ps(2);
        CHECK(!out[0] && failed == 1);
    }
    ps_word = "-p";
    ps(2);
    CHECK(!out[0] && !strcmp(err, "ps: -p: unknown option\nusage: ps\n") && failed == 1);
}

// Its name is everybody's, its path and arguments are its user's and root's.
TEST(who_sees_the_path) {
    static const struct { uint16_t who, whose; bool seen; } S[] = {
        {ALICE, ALICE, true}, {BOB, ALICE, false}, {0, ALICE, true}, {ALICE, 0, false}, {0, 0, true},
        {ALICE, SHELL_UID_NOBODY, false},
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        fresh(S[i].who);
        row(104, S[i].whose, S[i].whose == ALICE ? "alice" : "", "/home/x/private/prog.lua secret");
        core1_row_name(&rows[0], 16, 24);
        ps(1);
        CHECK(!strstr(out, "secret") == !S[i].seen && !strstr(out, "private") == !S[i].seen);
        CHECK(strstr(out, S[i].seen ? "2920 KB  /home/x/private/prog.lua secret\n" : "2920 KB  prog.lua\n"));
        CHECK(strstr(out, S[i].whose == ALICE ? "104  alice  0" : S[i].whose ? "104  nobody  0" : "104  root  0"));
        CHECK(strstr(out, "runs") && strstr(out, "3s") && strstr(out, "2.8s"));
    }
}

// The name others see, as each kind gives it: at the front, whole, without one, or wrong.
TEST(the_name_others_see) {
    static const struct { const char *what; size_t at, end; const char *is; } S[] = {
        {"lua -e secret", 0, 6, "lua -e"}, {"sd check, 1/2 blocks (50%)", 0, 8, "sd check"}, {"the prompt", 0, 10, "the prompt"},
        {"/home/x/secret", 14, 14, "-"},   {"/home/x/secret", 0, 0, "-"},                    {"", 0, 0, "-"},
        {"/a/b", 3, 200, "b"},             {"/a/b", 200, 210, "-"},                          {"/a/b", 9, 3, "-"},
        {"/a/b\n105  root\xc2\x9b" "2J", 3, 18, "b 105  root.2J"},
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        char end[48];
        fresh(BOB);
        row(104, ALICE, "alice", S[i].what);
        core1_row_name(&rows[0], S[i].at, S[i].end);
        ps(1);
        snprintf(end, sizeof end, "2920 KB  %s\n", S[i].is);
        CHECK(strstr(out, end) && !strstr(out, "secret") && !strstr(out, "50%"));
    }
    fresh(BOB);                         // a kind that says nothing of it
    row(104, ALICE, "alice", "/home/x/secret");
    ps(1);
    CHECK(strstr(out, "2920 KB  -\n"));
    core1_row_name(&rows[0], 8, 14);    // seeing it is no right to stop it
    char k[] = "kill", id[] = "104", *argv[] = {k, id};
    err[0] = '\0';
    n_killed = 0;
    kill_command(&me, 2, argv);
    CHECK(!n_killed && !strcmp(err, "kill: 104 was started by alice: only they and root may stop it\n"));
}

TEST(a_name_makes_no_row_of_its_own) {
    fresh(0);
    row(104, ALICE, "alice", "/home/a\n105  root\x1b[2J\t\x7f\xc3\xa4");
    ps(1);
    CHECK(strstr(out, "/home/a 105  root.[2J .\xc3\xa4\n"));
}

// What a session without a terminal would pass on (`ssh board ps`): C1 controls and what turns text around.
TEST(a_name_moves_no_terminal) {
    fresh(0);
    row(104, ALICE, "alice", "/home/a\xc2\x9b" "2J\x9b" "x\xe2\x80\xae" "b");
    ps(1);
    CHECK(strstr(out, "  /home/a.2J.x.b\n"));
    row(105, ALICE, "alice", "/home/\u00e4/\u041f\u0440\u0438\u0432\u0435\u0442 \u65e5\u672c\u8a9e");       // letters stay
    ps(1);
    CHECK(strstr(out, "  /home/\u00e4/\u041f\u0440\u0438\u0432\u0435\u0442 \u65e5\u672c\u8a9e\n"));
    goes_on = "why";
    char k[] = "kill", id[] = "104", *argv[] = {k, id};
    err[0] = 0;
    kill_command(&me, 2, argv);
    goes_on = NULL;
    CHECK(!strcmp(err, "kill: 104 /home/a.2J.x.b goes on: why\n"));
}

TEST(where) {
    static const struct { const shell_t *sh; bool cron, job; const char *is; } S[] = {
        {&console, false, false, "  0  "},  {&second, false, false, "  2  "}, {&second, false, true, "  2 %1  "},
        {&away, false, false, "  d3  "},    {&away, false, true, "  d3 %2  "}, {&runner, false, false, "  cron  "},
        {NULL, true, false, "  cron  "},    {NULL, false, false, "  -  "},    {&unknown, false, false, "  -  "},
        {NULL, false, true, "  -  "},
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        fresh(0);
        row(100, ALICE, "alice", "/x");
        rows[0].shell = S[i].sh;
        rows[0].cron = S[i].cron;
        rows[0].line = S[i].job ? &rows : NULL;
        ps(1);
        const char *line = strstr(out, "100  alice");
        CHECK(line && strlen(S[i].is) <= strlen(line));
        char got[16] = "";
        if (line)
            snprintf(got, sizeof got, "%s", line + 10);
        // The column is at least as wide as its name: compare without the blanks behind.
        size_t n = strlen(S[i].is) - 2;
        CHECK(!strncmp(got, S[i].is, n) && got[n] == ' ');
    }
}

TEST(states_and_times) {
    static const char *const state[] = {"runs", "waits", "asks", "stopping", "ends"};
    for (unsigned i = 0; i < 5; i++) {
        fresh(0);
        row(100, 0, "", "x");
        rows[0].state = (uint8_t)i;
        ps(1);
        CHECK(strstr(out, state[i]));
    }
    static const struct { uint32_t s; const char *age, *cpu; } T[] = {
        {0, " 0s ", " 0.0s "}, {59, " 59s ", " 59.0s "}, {60, " 1m ", " 1m00s "}, {3599, " 59m ", " 59m59s "},
        {3600, " 1h00m ", " 1h00m "}, {86399, " 23h59m ", " 23h59m "}, {86400, " 1d00h ", " 1d00h "},
        {40 * 86400 + 7200, " 40d02h ", " 40d02h "},
    };
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        fresh(0);
        row(100, 0, "", "x");
        rows[0].age_s = T[i].s;
        rows[0].cpu_us = 0;
        ps(1);
        CHECK(strstr(out, T[i].age));
        rows[0].age_s = 5;
        rows[0].cpu_us = T[i].s * 1000000ull;
        ps(1);
        CHECK(strstr(out, T[i].cpu));
    }
    fresh(0);
    row(4294967295u, 0, "", "sd check, 1/2 blocks (50%)");
    rows[0].mem_bytes = 0;
    ps(1);
    CHECK(strstr(out, "4294967295  root") && strstr(out, "  -  sd check, 1/2 blocks (50%)\n"));
}

static size_t longest(void) {
    size_t most = 0;
    for (const char *p = out; *p;) {
        size_t n = strcspn(p, "\n");
        most = n > most ? n : most;
        p += n + (p[n] == '\n');
    }
    return most;
}

TEST(a_terminal_cuts_the_line_and_a_pipe_does_not) {
    char path[170];
    memset(path, 'p', sizeof path - 1);
    path[sizeof path - 1] = '\0';
    for (columns = 1; columns < 260; columns++) {
        unsigned c = columns;
        fresh(0);
        columns = c;
        row(104, ALICE, "a-name-that-is16", path);      // the longest there is
        rows[0].shell = &away;
        rows[0].line = &rows;
        rows[0].state = CORE1_ROW_STOPPING;
        ps(1);
        CHECK(strstr(out, path));
        size_t whole = longest();
        terminal = true;
        ps(1);
        CHECK(columns < 72 || longest() < columns);
        CHECK(columns <= whole || strstr(out, path));
        CHECK(columns < 72 || columns > whole || longest() == columns - 1);
        CHECK(strstr(out, "  p"));                      // never nothing of it
        piped = true;
        ps(1);
        CHECK(strstr(out, path));
    }
    fresh(0);                           // not inside a character
    row(104, ALICE, "alice", "/\xc3\xa4\xc3\xa4\xc3\xa4\xc3\xa4");
    terminal = true;
    for (columns = 50; columns < 70; columns++) {
        ps(1);
        size_t n = strlen(out);
        CHECK(n > 2 && (unsigned char)out[n - 2] != 0xc3);
    }
}

static void kill_(const char *a, const char *b, const char *c) {
    char words[4][24];
    char *argv[5] = {words[0]};
    int argc = 1;
    const char *const in[] = {a, b, c};
    strcpy(words[0], "kill");
    for (unsigned i = 0; i < 3 && in[i]; i++) {
        snprintf(words[argc], sizeof words[0], "%s", in[i]);
        argv[argc] = words[argc];
        argc++;
    }
    argv[argc] = NULL;
    out[0] = err[0] = '\0';
    failed = 0;
    n_killed = n_jobs_killed = 0;
    kill_command(&me, argc, argv);
}

// Its user from any session, and root: nobody else (§4).
TEST(end_signals_change_nothing) {
    fresh(ALICE);
    row(104, ALICE, "alice", "/var/bin/mail");
    static const char *const ends[] = {"-9", "-KILL", "-15", "-TERM"};
    for (unsigned i = 0; i < 4; i++) {
        kill_(ends[i], "104", NULL);
        CHECK(n_killed == 1 && killed[0] == 104 && !failed && !strcmp(err, "stopping 104 /var/bin/mail\n"));
    }
    kill_("-9", "%1", NULL);
    CHECK(!n_killed && n_jobs_killed == 1 && !failed);
    kill_("-9", NULL, NULL);
    CHECK(!n_killed && failed == 1);
    kill_("-HUP", "104", NULL);
    CHECK(!n_killed && failed == 1 && strstr(err, "there are no signals"));
    kill_("104", "-9", NULL);
    CHECK(!n_killed && failed == 1);
}

TEST(who_may_kill) {
    fresh(ALICE);
    row(104, ALICE, "alice", "/var/bin/mail");
    row(109, BOB, "bob", "/home/bob/secret");
    row(110, 0, "", "sd check, 3 %");
    rows[0].shell = &second;
    kill_("104", NULL, NULL);
    CHECK(n_killed == 1 && killed[0] == 104 && !failed && !strcmp(err, "stopping 104 /var/bin/mail\n") && !out[0]);
    kill_("109", NULL, NULL);
    CHECK(!n_killed && failed == 1 && !strcmp(err, "kill: 109 was started by bob: only they and root may stop it\n"));
    kill_("110", NULL, NULL);
    CHECK(!n_killed && failed == 1 && !strcmp(err, "kill: 110 was started by root: only they and root may stop it\n"));
    me.login_uid = BOB;
    kill_("109", NULL, NULL);
    CHECK(n_killed == 1 && killed[0] == 109);
    kill_("104", NULL, NULL);
    CHECK(!n_killed && failed == 1);
    me.login_uid = 0;
    kill_("104", "109", "110");
    CHECK(n_killed == 3 && killed[0] == 104 && killed[1] == 109 && killed[2] == 110 && !failed);
}

// A plain number is always an ID: job 2 of this shell stays, and it says how it is stopped.
TEST(a_number_is_never_a_job) {
    fresh(ALICE);
    row(104, ALICE, "alice", "/prog");
    rows[0].line = &rows;
    kill_("2", NULL, NULL);
    CHECK(!n_killed && !n_jobs_killed && failed == 1 && !strcmp(err, "kill: no program 2; for job 2 of this shell: kill %2\n"));
    kill_("%2", NULL, NULL);
    CHECK(!n_killed && n_jobs_killed == 1 && !err[0]);
    kill_("107", NULL, NULL);           // it has ended
    CHECK(!n_killed && failed == 1 && !strcmp(err, "kill: no program 107 ('ps')\n"));
    kill_("107", "104", NULL);          // each by itself
    CHECK(n_killed == 1 && killed[0] == 104 && failed == 1);
    kill_("4294967400", NULL, NULL);    // 104, if it came round
    CHECK(!n_killed && failed == 1 && strstr(err, "no program"));
    kill_("99999999999999999999", NULL, NULL);
    CHECK(!n_killed && failed == 1);
}

TEST(wrong_words_kill_nothing) {
    static const char *const wrong[][2] = {{NULL, NULL}, {"104", "x"}, {"104x", NULL}, {"0", NULL}, {"0104", NULL}, {"", NULL},
                                           {"+104", NULL}, {"104", "%1"}, {"%1", "104"}, {"-1", "104"}, {"-104", NULL}};
    fresh(ALICE);
    row(104, ALICE, "alice", "/prog");
    for (unsigned i = 0; i < sizeof wrong / sizeof wrong[0]; i++) {
        kill_(wrong[i][0], wrong[i][1], NULL);
        CHECK(!n_killed && !n_jobs_killed && failed == 1 && strstr(err, "usage: kill <id>..."));
        CHECK(!strstr(err, "there are no signals") == (i < 9));
    }
}

TEST(what_cannot_be_stopped_goes_on) {
    fresh(0);
    row(104, 0, "", "sd\nformat");
    goes_on = "it can't be stopped part way";
    kill_("104", NULL, NULL);
    CHECK(failed == 1 && !strcmp(err, "kill: 104 sd format goes on: it can't be stopped part way\n"));
    goes_on = NULL;
}

TEST(the_number_of_a_job) {
    fresh(ALICE);
    row(104, ALICE, "alice", "/a");
    row(105, ALICE, "alice", "/b");
    rows[1].line = &rows;               // job 2 of the console, by the stub
    CHECK(shell_job_runid(&console, 2) == 105 && !shell_job_runid(&console, 1) && !shell_job_runid(&second, 2));
}

// --- `progmem` over the real list (src/shell/progmem_cmd.c); how its lines look: test_parts.c ----------------------------

_Noreturn void parts_broken(void) { abort(); }
const fs_cred_t FS_SYSTEM;
static fs_err_t stat_says;
static fs_stat_t stat_is;
fs_err_t fs_stat(const fs_cred_t *w, const char *path, fs_stat_t *st) {
    CHECK(w == &FS_SYSTEM && (!strcmp(path, "/var/bin/mail") || !strcmp(path, "/root/x")));
    *st = stat_is;
    return stat_says;
}

static void progmem(int argc) {
    static char name[] = "progmem", more[] = "-x", *argv[] = {name, more, NULL};
    out[0] = err[0] = '\0';
    failed = 0;
    progmem_command(&me, argc, argv);
}

TEST(what_is_shared) {
    static const uint8_t hash[PARTS_HASH] = {0xb8, 0x1e, 0x44, 0xd7};
    static uint8_t mem[2];
    part_file_t f = {.ino = 5, .gen = 2, .size = 900, .mtime = 77, .path = "/var/bin/mail"};
    part_ref_t a = {0}, b = {0};
    fresh(ALICE);
    progmem(1);
    CHECK(!strcmp(out, "nothing is shared\n") && !failed);
    row(104, ALICE, "alice", "/var/bin/mail");
    row(107, BOB, "bob", "/var/bin/mail");
    CHECK(parts_next(&a, 900) == PARTS_LOAD && parts_new(&a, 104, 900, &mem[0], 2048, 0, 2048, &f) && !parts_loaded(&a, hash));
    CHECK(parts_next(&b, 900) == PARTS_COMPARE && parts_join(&b, 107, 900, 2048, hash));
    stat_says = FS_OK;
    stat_is = (fs_stat_t){.id = {.ino = 5, .gen = 2}, .size = 900, .mtime = {.sec = 77}};
    progmem(1);
    static const char right[] = "  SIZE  HASH      USED  FILE\n"
                                "  2 KB  b81e44d7     2  /var/bin/mail\n"
                                "                        107 bob\n"
                                "                        104 alice\n"
                                "1 shared, 2 KB\n";
    CHECK(!strcmp(out, right) && !failed);
    // Another file there now: by each thing that tells it.
    for (int i = 0; i < 4; i++) {
        fs_stat_t was = stat_is;
        stat_is.id.ino += i == 0;
        stat_is.id.gen += i == 1;
        stat_is.size += i == 2;
        stat_is.mtime.sec += i == 3;
        progmem(1);
        CHECK(strstr(out, "/var/bin/mail (old: the file was replaced)\n"));
        stat_is = was;
    }
    static const fs_err_t gone[] = {FS_NOENT, FS_NOPATH, FS_NOTDIR};
    for (unsigned i = 0; i < 3; i++) {
        stat_says = gone[i];
        progmem(1);
        CHECK(strstr(out, "/var/bin/mail (old: the file is gone)\n"));
    }
    stat_says = FS_IO;                  // no card: nothing is known
    progmem(1);
    CHECK(!strcmp(out, right));
    n_rows = 1;                         // a user that isn't in the list of what runs: said, not left out
    progmem(1);
    CHECK(strstr(out, "107 ?\n") && strstr(out, "     2  /var"));
    progmem(2);
    CHECK(failed == 1 && !out[0] && strstr(err, "progmem: -x: unknown option\nusage: progmem\n"));
    CHECK(!parts_drop(&a) && parts_drop(&b) == &mem[0]);
    // A path that is no business of others.
    f.path = "/root/x";
    a = (part_ref_t){0};
    CHECK(parts_next(&a, 900) == PARTS_LOAD && parts_new(&a, 104, 900, &mem[0], 2048, 0, 2048, &f) && !parts_loaded(&a, hash));
    for (uint16_t uid = ALICE; uid <= BOB; uid++) {
        fresh(uid);
        row(104, ALICE, "alice", "/root/x");
        progmem(1);
        CHECK((strstr(out, "/root/") != NULL) == (uid == ALICE) && strstr(out, "x\n"));
    }
    CHECK(parts_drop(&a) == &mem[0]);
}

TEST_MAIN(
    RUN(what_is_shared);
    RUN(end_signals_change_nothing);
    RUN(who_may_kill);
    RUN(a_number_is_never_a_job);
    RUN(wrong_words_kill_nothing);
    RUN(a_name_moves_no_terminal);
    RUN(what_cannot_be_stopped_goes_on);
    RUN(the_number_of_a_job);
    RUN(the_list_as_the_note_has_it);
    RUN(a_stack_in_psram_is_said_beside_the_memory);
    RUN(what_is_used); RUN(sizes_to_two_digits); RUN(nothing_runs_and_wrong_words);
    RUN(who_sees_the_path);
    RUN(the_name_others_see);
    RUN(a_name_makes_no_row_of_its_own);
    RUN(where);
    RUN(states_and_times);
    RUN(a_terminal_cuts_the_line_and_a_pipe_does_not);
)
