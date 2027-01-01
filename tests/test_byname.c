// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/byname.c (docs/design/run-by-name.md §3, §4): the words that may be
// looked up, the search order for each kind of caller, the first regular file winning, the first
// line's grammar, and the refusals, against a card faked as a table of paths.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "shell/byname.h"
#include "test.h"

// --- the card, as a table ---------------------------------------------------------------------

typedef struct {
    const char *path;
    bool dir;                       // a directory, not a file
    const char *text;               // a file's start
    size_t len;                     // its length, when `text` holds NULs (0: strlen)
    const char *deny;               // the reason it can't be read, or NULL
    bool noexec;                    // not marked to run
    char own[48];                   // the path, for the ones made by filef()
} entry_t;

static entry_t card[160];
static int cards;
static const char *cwd = "/home/alice";
static size_t read_cap;             // the size of the last read asked
static int stats, heads;            // calls: a name that isn't one never touches the card
static char heads_of[8][BYNAME_PATH_MAX];
static const char *gate_no;         // why Lua may not be started, or NULL
static const char *native_no;       // why a native program may not be started, or NULL
static const char *installed;       // a native program that needs no gate
static bool lua_noexec;             // a Lua script may not run, though the caller's own could

static void reset(void) {
    memset(card, 0, sizeof(card));
    cards = 0;
    stats = heads = 0;
    cwd = "/home/alice";
    gate_no = native_no = NULL;
    lua_noexec = false;
    installed = NULL;
}

static void file(const char *path, const char *text) {
    card[cards++] = (entry_t){.path = path, .text = text};
}

// A file whose path is made here (a directory of many names), with `text`.
static void filef(const char *text, const char *fmt, ...) {
    entry_t *e = &card[cards++];
    *e = (entry_t){.text = text};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->own, sizeof(e->own), fmt, ap);
    va_end(ap);
    e->path = e->own;
}

static void plain(const char *path, const char *text) {       // readable, not marked to run
    card[cards++] = (entry_t){.path = path, .text = text, .noexec = true};
}

static void dir(const char *path) {
    card[cards++] = (entry_t){.path = path, .dir = true};
}

static void denied(const char *path, const char *why) {
    card[cards++] = (entry_t){.path = path, .text = "", .deny = why};
}

static entry_t *at(const char *path) {
    for (int i = 0; i < cards; i++)
        if (!strcmp(card[i].path, path))
            return &card[i];
    return NULL;
}

static bool is_file(void *ctx, const char *path) {
    (void)ctx;
    stats++;
    entry_t *e = at(path);
    return e && !e->dir;
}

static int head(void *ctx, const char *path, char *buf, size_t cap, const char **why) {
    (void)ctx;
    if (heads < 8)
        snprintf(heads_of[heads], sizeof(heads_of[0]), "%s", path);
    heads++;
    read_cap = cap;
    entry_t *e = at(path);
    CHECK(e && !e->dir);
    if (e->deny) {
        *why = e->deny;
        return -1;
    }
    size_t n = e->len ? e->len : strlen(e->text);
    if (n > cap)
        n = cap;
    memcpy(buf, e->text, n);
    return (int)n;
}

static bool resolve(void *ctx, const char *word, char *path, size_t size) {
    (void)ctx;
    int n = word[0] == '/' ? snprintf(path, size, "%s", word)
                           : snprintf(path, size, "%s/%s", cwd, word + (word[0] == '.' ? 2 : 0));
    if (n > 1 && (size_t)n < size && path[n - 1] == '/')     // as path_resolve() drops it
        path[n - 1] = '\0';
    return n >= 0 && (size_t)n < size;
}

// The files of `dir` (one level), as byname_card_t.list gives them.
static size_t list(void *ctx, const char *dir_path, const char *prefix, size_t plen,
                   char (*names)[BYNAME_NAME_MAX + 1], size_t max, bool *more) {
    (void)ctx;
    size_t dl = strlen(dir_path), n = 0;
    for (int i = 0; i < cards; i++) {
        const char *p = card[i].path;
        if (card[i].dir || strncmp(p, dir_path, dl) || p[dl] != '/' || strchr(p + dl + 1, '/') ||
            strncmp(p + dl + 1, prefix, plen) || !byname_name_ok(p + dl + 1))
            continue;
        if (n == max) {
            *more = true;
            break;
        }
        snprintf(names[n++], BYNAME_NAME_MAX + 1, "%s", p + dl + 1);
    }
    return n;
}

static byname_kind_t exec_asked;            // the kind the last may_exec() was asked for
static bool may_exec(void *ctx, const char *path_, byname_kind_t kind) {
    (void)ctx;
    exec_asked = kind;
    entry_t *e = at(path_);
    return e && !e->noexec && !e->deny && !(kind == BYNAME_LUA && lua_noexec);
}

static int gates;                           // times a gate was asked
static const char *gate(void *ctx, byname_kind_t kind, const char *path) {
    (void)ctx;
    gates++;
    CHECK(byname_is_app(kind));             // a shell script has none
    if (kind == BYNAME_NATIVE && path && installed && !strcmp(path, installed))
        return NULL;
    return kind == BYNAME_NATIVE ? native_no : gate_no;
}

static const byname_card_t fake = {is_file, head, resolve, list, may_exec, gate};

static char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX];
static script_opts_t opts;                      // what the last lookup or first line gave

static byname_kind_t find(const char *word, const char *user, int nwords) {
    return byname_find(word, user, nwords, &fake, NULL, path, sizeof(path), &opts, msg, sizeof(msg));
}

#define LUA_FILE "#!/sys/bin/lua\nprint('x')\n"
#define SH_FILE "echo hi\n"

// --- the name filter --------------------------------------------------------------------------

TEST(name_filter) {
    CHECK(byname_name_ok("plot"));
    CHECK(byname_name_ok("a"));
    CHECK(byname_name_ok("Backup_2-nightly"));
    CHECK(byname_name_ok("plot.lua"));          // a dot inside is a name: found as plot.lua
    CHECK(byname_name_ok("0x"));
    CHECK(byname_name_ok("a."));
    CHECK(!byname_name_ok(""));
    CHECK(!byname_name_ok(NULL));
    CHECK(!byname_name_ok("-n"));               // an option
    CHECK(!byname_name_ok("-"));
    CHECK(!byname_name_ok(".hidden"));
    CHECK(!byname_name_ok("."));
    CHECK(!byname_name_ok(".."));
    CHECK(!byname_name_ok("a b"));
    CHECK(!byname_name_ok("a/b"));
    CHECK(!byname_name_ok("caf\xc3\xa9"));      // ASCII only
    CHECK(!byname_name_ok("a*"));
    CHECK(!byname_name_ok("a:b"));
    CHECK(!byname_name_ok("a~"));
    char max[BYNAME_NAME_MAX + 2];
    memset(max, 'x', sizeof(max));
    max[BYNAME_NAME_MAX] = '\0';
    CHECK(byname_name_ok(max));                 // 32 bytes
    max[BYNAME_NAME_MAX] = 'x';
    max[BYNAME_NAME_MAX + 1] = '\0';
    CHECK(!byname_name_ok(max));                // 33
}

TEST(names_that_only_sos_has) {
    static const char *const own[] = {"sudo", "su", "login", "passwd", "secret", "pkg", "key", "user", "ssh", "wifi", "native", "which", "help", "sh", "chmod",
                                      "groups", "fw", "console", "time", "route", "doas", "chgrp"};
    for (unsigned i = 0; i < sizeof(own) / sizeof(*own); i++)
        CHECK(byname_is_sos_only(own[i]));
    static const char *const free_[] = {"less", "edit", "man", "watch", "tar", "unzip", "more", "lua", "python", "irc", "ls", "sud", "sudox", "Sudo", ""};
    for (unsigned i = 0; i < sizeof(free_) / sizeof(*free_); i++)
        CHECK(!byname_is_sos_only(free_[i]));
}

TEST(a_word_that_is_no_name_never_touches_the_card) {
    reset();
    file("/var/bin/-n", LUA_FILE);
    file("/var/bin/.x", LUA_FILE);
    CHECK_EQ(find("-n", NULL, 0), BYNAME_NOT);
    CHECK_EQ(find(".x", NULL, 0), BYNAME_NOT);
    CHECK_EQ(find("a b", NULL, 0), BYNAME_NOT);
    CHECK_EQ(find("", NULL, 0), BYNAME_NOT);
    CHECK_EQ(stats + heads, 0);
}

// --- the search -------------------------------------------------------------------------------

TEST(a_users_bin_then_var_bin) {
    reset();
    file("/home/alice/bin/plot", LUA_FILE);
    file("/var/bin/plot", SH_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/home/alice/bin/plot"));
    reset();
    file("/var/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
    reset();
    file("/home/alice/bin/plot", SH_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/home/alice/bin/plot"));
}

TEST(root_and_a_shell_with_no_user_look_in_var_bin_only) {
    reset();
    file("/home/alice/bin/plot", LUA_FILE);
    file("/home/root/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", NULL, 0), BYNAME_NOT);
    CHECK_EQ(find("plot", "", 0), BYNAME_NOT);      // an empty name is no user
    file("/var/bin/plot", SH_FILE);
    CHECK_EQ(find("plot", NULL, 0), BYNAME_SH);
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(find("plot", "", 0), BYNAME_SH);
}

TEST(never_the_working_directory) {
    reset();
    cwd = "/var/bin";
    file("/home/alice/plot", LUA_FILE);
    file("/home/alice/bin/other", LUA_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_NOT);
    CHECK(path[0] == '\0');
    file("/plot", LUA_FILE);
    CHECK_EQ(find("plot", NULL, 0), BYNAME_NOT);
}

TEST(a_user_sees_nobody_elses_bin) {
    reset();
    file("/home/bob/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_NOT);
}

TEST(the_first_regular_file_wins_even_if_it_may_not_run) {
    reset();
    denied("/home/alice/bin/plot", "permission denied");
    file("/var/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_REFUSED);     // not on to /var/bin
    CHECK(!strcmp(msg, "plot: permission denied"));
    CHECK_EQ(heads, 1);
    CHECK(!strcmp(heads_of[0], "/home/alice/bin/plot"));
}

TEST(a_directory_or_another_kind_is_passed_over) {
    reset();
    dir("/home/alice/bin/plot");
    file("/var/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
    reset();
    dir("/var/bin/plot");
    CHECK_EQ(find("plot", NULL, 0), BYNAME_NOT);
    CHECK_EQ(heads, 0);
}

TEST(a_file_named_with_a_slash_after_it_is_not_run) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    cwd = "/var/bin";
    CHECK_EQ(find("./plot/", NULL, 0), BYNAME_REFUSED);    // bash: Not a directory
    CHECK(!strcmp(msg, "./plot/: not a directory"));
}

TEST(nothing_found) {
    reset();
    CHECK_EQ(find("plot", "alice", 0), BYNAME_NOT);
    CHECK_EQ(find("plot", NULL, 0), BYNAME_NOT);
    CHECK_EQ(stats, 3);             // two for a user, one for root
    CHECK_EQ(heads, 0);
}

TEST(a_word_with_a_slash_names_a_file) {
    reset();
    file("/home/alice/bin/plot", LUA_FILE);
    file("/var/bin/plot", SH_FILE);
    file("/home/alice/plot", LUA_FILE);
    CHECK_EQ(find("./plot", "alice", 0), BYNAME_LUA);       // relative to the working directory
    CHECK(!strcmp(path, "/home/alice/plot"));
    CHECK_EQ(find("/var/bin/plot", "alice", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(find("/var/bin/plot", NULL, 0), BYNAME_SH);    // root too, by its path
    CHECK_EQ(find("./missing", "alice", 0), BYNAME_NOT);
    dir("/home/alice/d");
    CHECK_EQ(find("./d", "alice", 0), BYNAME_NOT);          // a directory is no script
    CHECK_EQ(find("/no/such/file", NULL, 0), BYNAME_NOT);
}

TEST(a_slash_word_is_not_held_to_the_name_filter) {
    reset();
    file("/home/alice/-x", LUA_FILE);
    file("/home/alice/.hid", LUA_FILE);
    file("/home/alice/a b", LUA_FILE);
    CHECK_EQ(find("./-x", "alice", 0), BYNAME_LUA);
    CHECK_EQ(find("-x", "alice", 0), BYNAME_NOT);           // no slash: an option
}

TEST(a_slash_path_that_does_not_fit) {
    reset();
    char big[BYNAME_PATH_MAX + 8];
    memset(big, 'a', sizeof(big));
    big[0] = '/';
    big[sizeof(big) - 1] = '\0';
    CHECK_EQ(find(big, NULL, 0), BYNAME_REFUSED);
    CHECK(strstr(msg, "path too long") != NULL);
    // A name whose path in /home/<user>/bin doesn't fit is passed over, not cut.
    char name[BYNAME_NAME_MAX + 1];
    memset(name, 'n', BYNAME_NAME_MAX);
    name[BYNAME_NAME_MAX] = '\0';
    char tiny[24];
    CHECK_EQ(byname_find(name, "alice", 0, &fake, NULL, tiny, sizeof(tiny), NULL, msg, sizeof(msg)),
             BYNAME_NOT);
}

// --- the first line ---------------------------------------------------------------------------

static byname_kind_t first(const char *text, size_t n, char *shown) {
    return byname_first_line(text, n, &opts, shown, BYNAME_SHOW_MAX + 1);
}

TEST(a_lua_first_line) {
    char shown[BYNAME_SHOW_MAX + 1];
    CHECK_EQ(first("#!/sys/bin/lua\n", 15, shown), BYNAME_LUA);
    CHECK_EQ(first("#!/sys/bin/lua\r\n", 16, shown), BYNAME_LUA);
    CHECK_EQ(first("#! /sys/bin/lua\n", 16, shown), BYNAME_LUA);
    CHECK_EQ(first("#!\t \t/sys/bin/lua \t \n", 21, shown), BYNAME_LUA);
    CHECK_EQ(first("#!/sys/bin/lua  \r\n", 18, shown), BYNAME_LUA);
    CHECK_EQ(first("#!/sys/bin/lua", 14, shown), BYNAME_LUA);       // no newline: the end
    CHECK_EQ(first("#!/sys/bin/lua\r", 15, shown), BYNAME_LUA);
    CHECK_EQ(first("#!/sys/bin/lua  ", 16, shown), BYNAME_LUA);
    CHECK_EQ(first("#!/sys/bin/lua\nprint(1)\n", 24, shown), BYNAME_LUA);
}

// A first line of `text`, whole; true when it is Lua with these options.
static bool lua_line(const char *text, bool psram, uint32_t limit) {
    char shown[BYNAME_SHOW_MAX + 1];
    return first(text, strlen(text), shown) == BYNAME_LUA && opts.psram == psram &&
           opts.limit == limit;
}

TEST(a_lua_first_line_may_give_luas_options) {
    CHECK(lua_line("#!/sys/bin/lua\n", false, 0));
    CHECK(lua_line("#!/sys/bin/lua -p\n", true, 0));
    CHECK(lua_line("#!/sys/bin/lua -m 512K\nprint(1)\n", false, 512u << 10));
    CHECK(lua_line("#!/sys/bin/lua -p -m 4M\n", true, 4u << 20));
    CHECK(lua_line("#! \t/sys/bin/lua\t-m  8M \t-p \r\n", true, 8u << 20));
    CHECK(lua_line("#!/sys/bin/lua -p -m 4M", true, 4u << 20));     // the end of the file
    CHECK(lua_line("#!/sys/bin/lua -f -m 4M\n", false, 4u << 20));
    char shown[BYNAME_SHOW_MAX + 1];
    static const char *const bad[] = {
        "/sys/bin/lua -x", "/sys/bin/lua -m", "/sys/bin/lua -m 9M", "/sys/bin/lua -m 1K",
        "/sys/bin/lua -m x", "/sys/bin/lua -p -p", "/sys/bin/lua -p -m 4M x",
        "/sys/bin/lua -p -m 4M -p", "/sys/bin/lua -b", "/sys/bin/lua -p4", "/sys/bin/lua-p",
        "/sys/bin/lua -e x", "/sys/bin/lua - p", "/sys/bin/lua a b c d e",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char text[BYNAME_READ_MAX];
        int n = snprintf(text, sizeof(text), "#!%s\n", bad[i]);
        CHECK_EQ(first(text, (size_t)n, shown), BYNAME_REFUSED);
        CHECK(!strcmp(shown, bad[i]));
        CHECK(!opts.psram && !opts.limit);      // a refused line leaves none
    }
    CHECK_EQ(first("#!/sys/bin/lua -p\0x\n", 20, shown), BYNAME_REFUSED);  // a NUL ends no word
    CHECK_EQ(first("#!/sys/bin/lua\0\n", 16, shown), BYNAME_REFUSED);
    CHECK_EQ(first("#!/sys/bin/lua -p\rx\n", 20, shown), BYNAME_REFUSED);
    // The options are in the 64 bytes: a line the read may have cut is not taken, though what was
    // read of it would pass.
    char text[BYNAME_READ_MAX + 1];
    memset(text, ' ', sizeof(text));
    memcpy(text, "#!/sys/bin/lua", 14);
    memcpy(text + BYNAME_READ_MAX - 6, "-m 16K", 6);
    CHECK_EQ(first(text, BYNAME_READ_MAX, shown), BYNAME_REFUSED);
    text[BYNAME_READ_MAX - 7] = '\n';                       // ended before it: whole
    CHECK_EQ(first(text, BYNAME_READ_MAX, shown), BYNAME_LUA);
}

TEST(no_shebang_is_a_shell_script) {
    char shown[BYNAME_SHOW_MAX + 1] = "x";
    CHECK_EQ(first("echo hi\n", 8, shown), BYNAME_SH);
    CHECK(shown[0] == '\0');
    CHECK_EQ(first("", 0, shown), BYNAME_SH);                       // an empty file
    CHECK_EQ(first("#", 1, shown), BYNAME_SH);
    CHECK_EQ(first("# a comment\n", 12, shown), BYNAME_SH);
    CHECK_EQ(first(" #!/sys/bin/lua\n", 16, shown), BYNAME_SH);     // `#!` is the first two bytes
    CHECK_EQ(first("#/sys/bin/lua\n", 14, shown), BYNAME_SH);
    CHECK_EQ(first("--#!/sys/bin/lua\n", 17, shown), BYNAME_SH);
}

TEST(any_other_shebang_is_refused) {
    char shown[BYNAME_SHOW_MAX + 1];
    CHECK_EQ(first("#!/usr/bin/env lua\n", 19, shown), BYNAME_REFUSED);
    CHECK(!strcmp(shown, "/usr/bin/env lua"));
    CHECK_EQ(first("#!/bin/sh\r\necho\n", 16, shown), BYNAME_REFUSED);
    CHECK(!strcmp(shown, "/bin/sh"));
    CHECK_EQ(first("#!/sys/bin/luax\n", 16, shown), BYNAME_REFUSED);
    CHECK_EQ(first("#!/sys/bin/lu\n", 14, shown), BYNAME_REFUSED);
    CHECK_EQ(first("#!/sys/bin/lua\rx\n", 17, shown), BYNAME_REFUSED);       // CR then more
    CHECK_EQ(first("#!/sys/bin/lua x\n", 17, shown), BYNAME_REFUSED);
    CHECK_EQ(first("#!\n", 3, shown), BYNAME_REFUSED);
    CHECK(shown[0] == '\0');
    CHECK_EQ(first("#!", 2, shown), BYNAME_REFUSED);
    CHECK_EQ(first("#!/SYS/BIN/LUA\n", 15, shown), BYNAME_REFUSED);
    CHECK_EQ(first("#!/home/alice/mylua\n", 20, shown), BYNAME_REFUSED);
}

// A first line may have BYNAME_HEAD_MAX (64) bytes before its end; 65 are read to see the end.
// `line` bytes of "#!/sys/bin/lua" and blanks, then `end` ('\n', or 0 for the end of the file).
static byname_kind_t of_length(size_t line, char end) {
    char text[BYNAME_READ_MAX + 32];
    memset(text, ' ', sizeof(text));
    memcpy(text, "#!/sys/bin/lua", 14);
    size_t n = line;
    if (end)
        text[n++] = end;
    if (n > BYNAME_READ_MAX)
        n = BYNAME_READ_MAX;                    // what the caller's read gives
    char shown[BYNAME_SHOW_MAX + 1];
    return byname_first_line(text, n, &opts, shown, sizeof(shown));
}

TEST(a_first_line_of_64_bytes_is_read_whole_and_65_is_refused) {
    CHECK_EQ(of_length(63, '\n'), BYNAME_LUA);
    CHECK_EQ(of_length(64, '\n'), BYNAME_LUA);          // LF is the 65th byte read
    CHECK_EQ(of_length(64, 0), BYNAME_LUA);             // the file ends after 64
    CHECK_EQ(of_length(63, 0), BYNAME_LUA);
    CHECK_EQ(of_length(65, '\n'), BYNAME_REFUSED);      // no end among the 65 bytes read
    CHECK_EQ(of_length(65, 0), BYNAME_REFUSED);         // the read is full: it may go on
    CHECK_EQ(of_length(80, '\n'), BYNAME_REFUSED);
    // With CR LF: the CR is part of the 64.
    char text[BYNAME_READ_MAX];
    memset(text, ' ', sizeof(text));
    memcpy(text, "#!/sys/bin/lua", 14);
    text[BYNAME_HEAD_MAX - 1] = '\r';
    text[BYNAME_HEAD_MAX] = '\n';
    char shown[BYNAME_SHOW_MAX + 1];
    CHECK_EQ(byname_first_line(text, BYNAME_READ_MAX, &opts, shown, sizeof(shown)), BYNAME_LUA);
    // A long interpreter line shows its first 40 bytes after the "#!".
    char longline[BYNAME_READ_MAX];
    memset(longline, 'a', sizeof(longline));
    memcpy(longline, "#!", 2);
    CHECK_EQ(byname_first_line(longline, sizeof(longline), NULL, shown, sizeof(shown)), BYNAME_REFUSED);
    CHECK_EQ(strlen(shown), (size_t)BYNAME_SHOW_MAX);
    CHECK(shown[0] == 'a' && shown[BYNAME_SHOW_MAX - 1] == 'a');
}

TEST(what_is_shown_is_printable) {
    char shown[BYNAME_SHOW_MAX + 1];
    CHECK_EQ(first("#!/x\x1b[2Jy\x01\x7f\xc3\xa9\n", 14, shown), BYNAME_REFUSED);
    CHECK(!strcmp(shown, "/x?[2Jy???" "?"));
    // A small buffer is filled to its size, NUL-terminated.
    char tiny[5];
    CHECK_EQ(byname_first_line("#!/usr/bin/env lua\n", 19, NULL, tiny, sizeof(tiny)), BYNAME_REFUSED);
    CHECK(!strcmp(tiny, "/usr"));
    CHECK_EQ(byname_first_line("#!/usr/bin/env lua\n", 19, NULL, NULL, 0), BYNAME_REFUSED);
}

// --- find() with the first line ---------------------------------------------------------------

TEST(find_says_what_a_file_is) {
    reset();
    file("/var/bin/l", LUA_FILE);
    file("/var/bin/s", SH_FILE);
    file("/var/bin/e", "");
    file("/var/bin/e2", "#!/sys/bin/lua");
    CHECK_EQ(find("l", NULL, 3), BYNAME_LUA);           // a Lua script takes words
    CHECK_EQ(find("s", NULL, 0), BYNAME_SH);
    CHECK_EQ(find("e", NULL, 0), BYNAME_SH);            // empty: an empty shell script
    CHECK_EQ(find("e2", NULL, 0), BYNAME_LUA);          // only the line: an empty Lua script
}

TEST(a_shell_script_takes_no_words) {
    reset();
    file("/var/bin/backup", SH_FILE);
    CHECK_EQ(find("backup", NULL, 1), BYNAME_REFUSED);
    CHECK(!strcmp(msg, "backup: a shell script takes no words"));
    CHECK_EQ(find("backup", NULL, 0), BYNAME_SH);
    reset();
    file("/var/bin/plot", "#!/usr/bin/env lua\nprint()\n");
    CHECK_EQ(find("plot", NULL, 2), BYNAME_REFUSED);        // the interpreter is the reason
    CHECK(!strcmp(msg, "plot: unknown interpreter '/usr/bin/env lua' (#!/sys/bin/lua [-p | -s] [-m <size>] [-f] runs Lua)"));
}

TEST(an_unknown_interpreter_is_refused_with_the_line) {
    reset();
    file("/home/alice/bin/plot", "#!/usr/bin/env lua\n");
    file("/var/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", "alice", 0), BYNAME_REFUSED);     // not on to /var/bin
    CHECK(!strcmp(msg, "plot: unknown interpreter '/usr/bin/env lua' (#!/sys/bin/lua [-p | -s] [-m <size>] [-f] runs Lua)"));
    reset();
    file("/var/bin/plot", "#!/sys/bin/lua -m 512\n");
    CHECK_EQ(find("plot", NULL, 0), BYNAME_REFUSED);
    CHECK(strstr(msg, "unknown interpreter '/sys/bin/lua -m 512'") != NULL);
    CHECK(!opts.psram && !opts.limit);
    reset();
    file("/var/bin/plot", "#!/sys/bin/lua -p -m 512K\n");
    CHECK_EQ(find("plot", NULL, 2), BYNAME_LUA);
    CHECK(opts.psram && opts.limit == 512u << 10);
    file("/var/bin/x", SH_FILE);
    CHECK_EQ(find("x", NULL, 0), BYNAME_SH);
    CHECK(!opts.psram && !opts.limit);              // not the last one's
}

TEST(a_long_first_line_is_an_unknown_interpreter) {
    reset();
    char text[200];
    memset(text, 'z', sizeof(text));
    memcpy(text, "#!/sys/bin/lua", 14);
    memset(text + 14, ' ', 120);                    // a line well over 64 bytes
    text[199] = '\n';
    card[cards++] = (entry_t){.path = "/var/bin/long", .text = text, .len = sizeof(text)};
    CHECK_EQ(find("long", NULL, 0), BYNAME_REFUSED);
    CHECK(strstr(msg, "long: unknown interpreter '/sys/bin/lua") != NULL);
}

TEST(find_reads_one_byte_past_the_longest_line) {
    reset();
    char line64[BYNAME_READ_MAX + 1], line65[BYNAME_READ_MAX + 2];
    memset(line64, ' ', sizeof(line64));
    memcpy(line64, "#!/sys/bin/lua", 14);
    line64[BYNAME_HEAD_MAX] = '\n';
    line64[BYNAME_HEAD_MAX + 1] = '\0';
    memcpy(line65, line64, sizeof(line64));
    line65[BYNAME_HEAD_MAX] = ' ';
    line65[BYNAME_HEAD_MAX + 1] = '\n';
    line65[BYNAME_HEAD_MAX + 2] = '\0';
    file("/var/bin/ok", line64);
    file("/var/bin/long", line65);
    CHECK_EQ(find("ok", NULL, 0), BYNAME_LUA);
    CHECK_EQ(read_cap, (size_t)BYNAME_READ_MAX);
    CHECK_EQ(find("long", NULL, 0), BYNAME_REFUSED);
    CHECK(strstr(msg, "long: unknown interpreter") != NULL);
}

TEST(a_name_in_a_message_is_cut) {
    reset();
    char name[BYNAME_NAME_MAX + 1];
    memset(name, 'n', BYNAME_NAME_MAX);
    name[BYNAME_NAME_MAX] = '\0';
    char p[64];
    snprintf(p, sizeof(p), "/var/bin/%s", name);
    denied(p, "no");
    CHECK_EQ(find(name, NULL, 0), BYNAME_REFUSED);
    CHECK(strlen(msg) < BYNAME_MSG_MAX);
}

TEST(an_unreadable_file_is_refused_with_the_reason) {
    reset();
    denied("/var/bin/secret", "permission denied");
    CHECK_EQ(find("secret", NULL, 0), BYNAME_REFUSED);
    CHECK(!strcmp(msg, "secret: permission denied"));
    CHECK_EQ(find("secret", "alice", 0), BYNAME_REFUSED);
}

TEST(the_first_line_is_read_once_and_only_that_much) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    CHECK_EQ(find("plot", NULL, 0), BYNAME_LUA);
    CHECK_EQ(heads, 1);
    CHECK_EQ(BYNAME_HEAD_MAX, 64);
    CHECK_EQ(BYNAME_READ_MAX, 65);
}


// --- which ------------------------------------------------------------------------------------

static char out[BYNAME_MSG_MAX];

static bool which(const char *word, const char *user) {
    return byname_which(word, user, &fake, NULL, out, sizeof(out));
}

TEST(which_says_what_a_name_runs) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/backup", SH_FILE);
    file("/home/alice/bin/x", SH_FILE);
    CHECK(which("plot", "alice") && !strcmp(out, "/var/bin/plot (lua)"));
    CHECK(which("backup", "alice") && !strcmp(out, "/var/bin/backup (sh)"));
    CHECK(which("x", "alice") && !strcmp(out, "/home/alice/bin/x (sh)"));
    CHECK(!which("y", "alice") && !strcmp(out, "not found"));
    CHECK(!which("x", NULL) && !strcmp(out, "not found"));      // root's shell: no home
    CHECK(which("plot", NULL) && !strcmp(out, "/var/bin/plot (lua)"));
}

TEST(which_shows_why_a_file_that_is_found_may_not_run) {
    reset();
    plain("/var/bin/nox", LUA_FILE);
    plain("/var/bin/nosh", SH_FILE);
    file("/var/bin/env", "#!/usr/bin/env lua\nprint(1)\n");
    denied("/var/bin/hid", "permission denied");
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/back", SH_FILE);
    CHECK(which("nox", NULL) && !strcmp(out, "/var/bin/nox (not marked to run)"));
    CHECK(which("nosh", NULL) && !strcmp(out, "/var/bin/nosh (not marked to run)"));
    CHECK(which("env", NULL) &&
          !strcmp(out, "/var/bin/env (unknown interpreter '/usr/bin/env lua')"));
    CHECK(which("hid", NULL) && !strcmp(out, "/var/bin/hid (can't be read: permission denied)"));
    gate_no = "ls -l /sys/bin/lua";                  // Lua's gate refuses this caller
    CHECK(which("plot", NULL) &&
          !strcmp(out, "/var/bin/plot (lua, not allowed: ls -l /sys/bin/lua)"));
    CHECK(which("back", NULL) && !strcmp(out, "/var/bin/back (sh)"));    // no gate on `sh`
    CHECK(which("nosh", NULL) && !strcmp(out, "/var/bin/nosh (not marked to run)"));
}

TEST(which_follows_the_first_regular_file_as_the_command_line_does) {
    reset();
    plain("/home/alice/bin/plot", LUA_FILE);         // the user's, not marked: stops the search
    file("/var/bin/plot", LUA_FILE);
    dir("/home/alice/bin/d");
    file("/var/bin/d", SH_FILE);
    CHECK(which("plot", "alice") && !strcmp(out, "/home/alice/bin/plot (not marked to run)"));
    CHECK(which("d", "alice") && !strcmp(out, "/var/bin/d (sh)"));      // a directory is passed over
}

TEST(which_takes_a_word_with_a_slash_as_a_path) {
    reset();
    file("/home/alice/tool", LUA_FILE);
    file("/home/alice/-x", SH_FILE);
    CHECK(which("./tool", "alice") && !strcmp(out, "/home/alice/tool (lua)"));
    CHECK(which("/home/alice/tool", NULL) && !strcmp(out, "/home/alice/tool (lua)"));
    CHECK(!which("./none", "alice") && !strcmp(out, "not found"));
    char longw[BYNAME_PATH_MAX + 8];
    memset(longw, 'a', sizeof(longw));
    longw[0] = '/';
    longw[sizeof(longw) - 1] = '\0';
    CHECK(!which(longw, NULL) && !strcmp(out, "path too long"));
    int before = stats;
    CHECK(!which("-x", "alice") && !strcmp(out, "not found"));          // not a name
    CHECK(!which(".", "alice") && !which("", "alice") && stats == before);
}

TEST(which_with_no_card_callbacks_says_nothing_of_the_gate_or_the_flag) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    byname_card_t bare = {.is_file = is_file, .head = head, .resolve = resolve};
    CHECK(byname_which("plot", NULL, &bare, NULL, out, sizeof(out)) && !strcmp(out, "/var/bin/plot (lua)"));
    CHECK(!byname_which(NULL, NULL, &bare, NULL, out, sizeof(out)));
    CHECK(!byname_which("plot", NULL, NULL, NULL, out, sizeof(out)));
}

// --- the names Tab and help offer -------------------------------------------------------------

static char got[BYNAME_TAB_MAX * 2 + 4][BYNAME_NAME_MAX + 1];
static byname_kind_t got_kind[BYNAME_TAB_MAX * 2 + 4];
static size_t ngot;

static void take(const char *name, byname_kind_t kind, void *arg) {
    (void)arg;
    CHECK(ngot < sizeof(got) / sizeof(got[0]));
    snprintf(got[ngot], sizeof(got[0]), "%s", name);
    got_kind[ngot++] = kind;
}

static byname_scratch_t scratch;
static bool more;

static size_t names(const char *prefix, const char *user) {
    ngot = 0;
    return byname_names(prefix, 0, user, &fake, NULL, &scratch, take, NULL, &more);
}

static bool has(const char *name) {
    for (size_t i = 0; i < ngot; i++)
        if (!strcmp(got[i], name))
            return true;
    return false;
}

TEST(names_are_the_runnable_ones_the_users_bin_first_each_sorted) {
    reset();
    file("/home/alice/bin/zed", LUA_FILE);
    file("/home/alice/bin/alpha", SH_FILE);
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/backup", SH_FILE);
    CHECK_EQ(names("", "alice"), 4);
    CHECK(!strcmp(got[0], "alpha") && got_kind[0] == BYNAME_SH);
    CHECK(!strcmp(got[1], "zed") && got_kind[1] == BYNAME_LUA);
    CHECK(!strcmp(got[2], "backup") && !strcmp(got[3], "plot"));
    CHECK(!more);
    CHECK_EQ(names("", NULL), 2);                   // root, or no user: /var/bin alone
    CHECK(!strcmp(got[0], "backup") && !strcmp(got[1], "plot"));
    CHECK_EQ(names("", ""), 2);
}

TEST(names_leave_out_what_the_caller_may_not_run) {
    reset();
    plain("/var/bin/nox", LUA_FILE);                // not marked to run
    file("/var/bin/env", "#!/usr/bin/env lua\n");   // an interpreter that isn't one
    denied("/var/bin/hid", "permission denied");
    dir("/var/bin/dd");
    file("/var/bin/a b", SH_FILE);                  // can't be a name
    file("/var/bin/.dot", SH_FILE);
    file("/var/bin/lua1", LUA_FILE);
    file("/var/bin/sh1", SH_FILE);
    CHECK_EQ(names("", "alice"), 2);
    CHECK(has("lua1") && has("sh1"));
    gate_no = "ls -l /sys/bin/lua";                 // Lua's gate refuses the caller: its apps go
    CHECK_EQ(names("", "alice"), 1);
    CHECK(has("sh1"));
}

TEST(a_name_in_the_users_bin_hides_the_systems_even_when_it_may_not_run) {
    reset();
    plain("/home/alice/bin/plot", LUA_FILE);        // the lookup stops here: `plot` won't run
    file("/var/bin/plot", LUA_FILE);
    file("/home/alice/bin/mine", SH_FILE);
    file("/var/bin/mine", SH_FILE);
    dir("/home/alice/bin/dd");
    file("/var/bin/dd", SH_FILE);                   // a directory of that name is passed over
    CHECK_EQ(names("", "alice"), 2);
    CHECK(has("mine") && has("dd") && !has("plot"));
    CHECK_EQ(names("", NULL), 3);                   // root: /var/bin's all
}

TEST(names_start_with_the_prefix_and_only_those_are_read) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/plotter", LUA_FILE);
    file("/var/bin/backup", SH_FILE);
    file("/var/bin/Plot", SH_FILE);
    heads = 0;
    CHECK_EQ(names("plo", NULL), 2);
    CHECK_EQ(heads, 2);                             // backup and Plot weren't opened
    CHECK_EQ(names("zzz", NULL), 0);
    CHECK_EQ(names("Plot", NULL), 1);
    CHECK_EQ(names(NULL, NULL), 4);                 // no prefix: all
}

TEST(a_directory_of_many_names_gives_the_first_64_and_says_more) {
    reset();
    for (int i = 0; i < BYNAME_TAB_MAX + 6; i++)
        filef(SH_FILE, "/var/bin/n%03d", i);
    heads = 0;
    CHECK_EQ(names("", NULL), BYNAME_TAB_MAX);
    CHECK(more);
    CHECK_EQ(heads, BYNAME_TAB_MAX);                // 64 first lines read, no more
    reset();
    for (int i = 0; i < BYNAME_TAB_MAX; i++)        // exactly 64: all of them
        filef(SH_FILE, "/var/bin/n%03d", i);
    CHECK_EQ(names("", NULL), BYNAME_TAB_MAX);
    CHECK(!more);
    reset();                                        // 64 in each of the two bins: 128
    for (int i = 0; i < BYNAME_TAB_MAX; i++) {
        filef(SH_FILE, "/var/bin/s%03d", i);
        filef(LUA_FILE, "/home/alice/bin/u%03d", i);
    }
    CHECK_EQ(names("", "alice"), 2 * BYNAME_TAB_MAX);
    CHECK(!strcmp(got[0], "u000") && !strcmp(got[BYNAME_TAB_MAX], "s000"));
}

TEST(which_names_the_reason_a_run_gives_gate_first_then_the_mark_for_the_runs_credential) {
    reset();
    plain("/var/bin/nox", LUA_FILE);
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/back", SH_FILE);
    gate_no = "ls -l /sys/bin/lua";
    CHECK(which("nox", NULL) && !strcmp(out, "/var/bin/nox (lua, not allowed: ls -l /sys/bin/lua)"));
    gate_no = NULL;
    CHECK(which("nox", NULL) && !strcmp(out, "/var/bin/nox (not marked to run)"));
    lua_noexec = true;                              // the credential the script runs as may not
    CHECK(which("plot", NULL) && !strcmp(out, "/var/bin/plot (not marked to run)"));
    CHECK_EQ(exec_asked, BYNAME_LUA);
    CHECK(which("back", NULL) && !strcmp(out, "/var/bin/back (sh)"));
    CHECK_EQ(exec_asked, BYNAME_SH);
}

#define NATIVE_FILE "\177ELF\x01"

TEST(a_native_program_is_told_by_its_first_four_bytes) {
    char shown[BYNAME_SHOW_MAX + 1];
    CHECK_EQ(first("\177ELF", 4, shown), BYNAME_NATIVE);
    CHECK_EQ(first("\177EL", 3, shown), BYNAME_SH);
    CHECK(!shown[0]);
    CHECK_EQ(first("\177ELF\0\0#!/x\n", 11, shown), BYNAME_NATIVE);
    CHECK_EQ(first("\177elf", 4, shown), BYNAME_SH);
    CHECK_EQ(first(" \177ELF", 5, shown), BYNAME_SH);
    CHECK_EQ(first("#!\177ELF\n", 7, shown), BYNAME_REFUSED);
    CHECK_EQ(first("YAFF\x06", 5, shown), BYNAME_NATIVE);       // the format before: refused when it starts, never run line by line
    CHECK_EQ(first("YAF", 3, shown), BYNAME_SH);
    CHECK(!strcmp(byname_runner(BYNAME_NATIVE), "native") && !strcmp(byname_runner(BYNAME_LUA), "lua") &&
          !strcmp(byname_runner(BYNAME_SH), "sh"));
    CHECK(byname_is_app(BYNAME_NATIVE) && byname_is_app(BYNAME_LUA) && !byname_is_app(BYNAME_SH) &&
          !byname_is_app(BYNAME_NOT) && !byname_is_app(BYNAME_REFUSED));
}

TEST(a_native_program_is_found_as_a_script_is_and_takes_words) {
    reset();
    file("/var/bin/cc", NATIVE_FILE);
    file("/home/alice/bin/hello", NATIVE_FILE);
    opts.limit = 1;
    CHECK_EQ(find("cc", "alice", 5), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/cc") && !opts.limit && !opts.psram && !msg[0]);
    CHECK_EQ(find("hello", "alice", 0), BYNAME_NATIVE);
    CHECK_EQ(find("hello", NULL, 0), BYNAME_NOT);       // root looks in no home
}

TEST(each_kind_has_its_own_gate_asked_once) {
    reset();
    file("/var/bin/cc", NATIVE_FILE);
    file("/var/bin/ld", NATIVE_FILE);
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/draw", LUA_FILE);
    file("/var/bin/back", SH_FILE);
    gates = 0;
    CHECK_EQ(names("", NULL), 5);
    CHECK_EQ(gates, 2);                                 // Lua's, native programs'
    CHECK(!strcmp(got[1], "cc") && got_kind[1] == BYNAME_NATIVE);
    CHECK(which("cc", NULL) && !strcmp(out, "/var/bin/cc (native)"));
    CHECK_EQ(exec_asked, BYNAME_NATIVE);
    native_no = "ls -l /sys/bin/native";
    gates = 0;
    CHECK_EQ(names("", NULL), 3);
    CHECK_EQ(gates, 4);                                 // closed: each program in /var/bin may be one that needs none
    CHECK(has("plot") && has("draw") && has("back"));
    installed = "/var/bin/ld";
    CHECK_EQ(names("", NULL), 4);
    CHECK(has("ld") && !has("cc"));
    CHECK(which("ld", NULL) && !strcmp(out, "/var/bin/ld (native)"));
    file("/home/alice/bin/mine", NATIVE_FILE);          // her own isn't root's: not asked again
    gates = 0;
    CHECK_EQ(names("m", "alice"), 0);
    CHECK_EQ(gates, 1);
    plain("/var/bin/off", NATIVE_FILE);                 // the mark first: a start asks it first
    CHECK(which("off", NULL) && !strcmp(out, "/var/bin/off (not marked to run)"));
    CHECK(which("cc", NULL) && !strcmp(out, "/var/bin/cc (native, not allowed: ls -l /sys/bin/native)"));
    CHECK(which("plot", NULL) && !strcmp(out, "/var/bin/plot (lua)"));
    native_no = NULL;
    gate_no = "ls -l /sys/bin/lua";
    CHECK_EQ(names("", NULL), 3);
    CHECK(has("cc") && has("ld") && has("back"));
}

TEST(names_ask_the_execute_mark_for_the_kind_and_leave_out_a_lua_app_its_credential_may_not_run) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    file("/var/bin/back", SH_FILE);
    lua_noexec = true;
    CHECK_EQ(names("", NULL), 1);
    CHECK(has("back") && !has("plot"));
    lua_noexec = false;
    CHECK_EQ(names("", NULL), 2);
}

TEST(a_prefix_that_cannot_start_a_name_asks_nothing_of_the_card) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    CHECK(byname_prefix_ok("") && byname_prefix_ok("pl") && byname_prefix_ok("a-b_c.d"));
    CHECK(!byname_prefix_ok(NULL) && !byname_prefix_ok("-") && !byname_prefix_ok(".x") &&
          !byname_prefix_ok("a/b") && !byname_prefix_ok("a b") && !byname_prefix_ok("caf\xc3\xa9"));
    char longp[BYNAME_NAME_MAX + 2];
    memset(longp, 'a', sizeof(longp));
    longp[BYNAME_NAME_MAX] = '\0';
    CHECK(byname_prefix_ok(longp));
    longp[BYNAME_NAME_MAX] = 'a';
    longp[BYNAME_NAME_MAX + 1] = '\0';
    CHECK(!byname_prefix_ok(longp));
    int before = heads + stats;
    CHECK_EQ(names("-x", "alice"), 0);
    CHECK_EQ(names(".", "alice"), 0);
    CHECK_EQ(names("a/b", "alice"), 0);
    CHECK_EQ(names("pl ", "alice"), 0);
    CHECK_EQ(heads + stats, before);
    CHECK_EQ(names("pl", "alice"), 1);
}

TEST(a_limit_bounds_the_names_looked_at_in_all_both_directories) {
    reset();
    for (int i = 0; i < 10; i++) {
        filef(SH_FILE, "/home/alice/bin/h%02d", i);
        filef(SH_FILE, "/var/bin/s%02d", i);
    }
    heads = 0;
    ngot = 0;
    CHECK_EQ(byname_names("", 16, "alice", &fake, NULL, &scratch, take, NULL, &more), 16);
    CHECK(more);
    CHECK_EQ(heads, 16);                            // ten of the user's, six of the system's
    CHECK(has("h09") && has("s05") && !has("s06"));
    ngot = 0;
    CHECK_EQ(byname_names("", 20, "alice", &fake, NULL, &scratch, take, NULL, &more), 20);
    CHECK(!more);                                   // exactly all of them
    CHECK_EQ(byname_names("", 10, "alice", &fake, NULL, &scratch, take, NULL, &more), 10);
    CHECK(more);                                    // the user's alone, and /var/bin has some
    CHECK_EQ(byname_names("zz", 4, "alice", &fake, NULL, &scratch, take, NULL, &more), 0);
    CHECK(!more);
}

TEST(names_with_no_lister_or_scratch_give_nothing) {
    reset();
    file("/var/bin/plot", LUA_FILE);
    byname_card_t bare = {.is_file = is_file, .head = head, .resolve = resolve};
    ngot = 0;
    CHECK_EQ(byname_names("", 0, NULL, &bare, NULL, &scratch, take, NULL, &more), 0);
    CHECK_EQ(byname_names("", 0, NULL, &fake, NULL, NULL, take, NULL, &more), 0);
    CHECK_EQ(byname_names("", 0, NULL, NULL, NULL, &scratch, take, NULL, &more), 0);
    CHECK_EQ(byname_names("", 0, NULL, &fake, NULL, &scratch, NULL, NULL, NULL), 0);
    CHECK_EQ(byname_names("", 0, NULL, &fake, NULL, &scratch, take, NULL, NULL), 1);   // `more` may be NULL
}

TEST_MAIN(
    RUN(name_filter);
    RUN(names_that_only_sos_has);
    RUN(a_word_that_is_no_name_never_touches_the_card);
    RUN(a_users_bin_then_var_bin);
    RUN(root_and_a_shell_with_no_user_look_in_var_bin_only);
    RUN(never_the_working_directory);
    RUN(a_file_named_with_a_slash_after_it_is_not_run);
    RUN(a_user_sees_nobody_elses_bin);
    RUN(the_first_regular_file_wins_even_if_it_may_not_run);
    RUN(a_directory_or_another_kind_is_passed_over);
    RUN(nothing_found);
    RUN(a_word_with_a_slash_names_a_file);
    RUN(a_slash_word_is_not_held_to_the_name_filter);
    RUN(a_slash_path_that_does_not_fit);
    RUN(a_lua_first_line);
    RUN(a_lua_first_line_may_give_luas_options);
    RUN(no_shebang_is_a_shell_script);
    RUN(any_other_shebang_is_refused);
    RUN(a_first_line_of_64_bytes_is_read_whole_and_65_is_refused);
    RUN(what_is_shown_is_printable);
    RUN(find_says_what_a_file_is);
    RUN(a_shell_script_takes_no_words);
    RUN(an_unknown_interpreter_is_refused_with_the_line);
    RUN(a_long_first_line_is_an_unknown_interpreter);
    RUN(find_reads_one_byte_past_the_longest_line);
    RUN(a_name_in_a_message_is_cut);
    RUN(an_unreadable_file_is_refused_with_the_reason);
    RUN(the_first_line_is_read_once_and_only_that_much);
    RUN(which_says_what_a_name_runs);
    RUN(which_shows_why_a_file_that_is_found_may_not_run);
    RUN(which_follows_the_first_regular_file_as_the_command_line_does);
    RUN(which_takes_a_word_with_a_slash_as_a_path);
    RUN(which_with_no_card_callbacks_says_nothing_of_the_gate_or_the_flag);
    RUN(names_are_the_runnable_ones_the_users_bin_first_each_sorted);
    RUN(names_leave_out_what_the_caller_may_not_run);
    RUN(a_name_in_the_users_bin_hides_the_systems_even_when_it_may_not_run);
    RUN(names_start_with_the_prefix_and_only_those_are_read);
    RUN(a_directory_of_many_names_gives_the_first_64_and_says_more);
    RUN(which_names_the_reason_a_run_gives_gate_first_then_the_mark_for_the_runs_credential);
    RUN(a_native_program_is_told_by_its_first_four_bytes);
    RUN(a_native_program_is_found_as_a_script_is_and_takes_words);
    RUN(each_kind_has_its_own_gate_asked_once);
    RUN(names_ask_the_execute_mark_for_the_kind_and_leave_out_a_lua_app_its_credential_may_not_run);
    RUN(a_prefix_that_cannot_start_a_name_asks_nothing_of_the_card);
    RUN(a_limit_bounds_the_names_looked_at_in_all_both_directories);
    RUN(names_with_no_lister_or_scratch_give_nothing);
)
