// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/motd.c: root's message at a login, over the file layer's card in memory and, as its
// twin, over ext4: what is shown, what is cut, and that anything wrong shows nothing.

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "files/files.h"
#include "files/motd.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"

#include "test.h"

static bool card = true;
bool sdcard_mounted(void) { return card; }
uint32_t sdcard_generation(void) { return 1; }

static const fs_cred_t alice = {.uid = 1000, .gid = 1000};
static const fs_cred_t *who;
const fs_cred_t *files_cred(const shell_t *sh) { (void)sh; return who; }

static char out[4096];
static size_t out_len;
void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    CHECK(out_len + len < sizeof(out));
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    shell_write(sh, line, strlen(line));
}
void shell_term_flush(shell_t *sh) { (void)sh; }

#define CUT "[/var/conf/motd is cut here: 1024 bytes at most]\n"

static void fresh(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    card = true;
    who = &alice;
}

static void put(const char *text, size_t len) {
    fresh();
    CHECK_EQ(fs_mem_put(MOTD_PATH, text, len), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, MOTD_PATH, 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, MOTD_PATH, 0644), FS_OK);
}

static const char *shown(void) {
    static shell_t sh;
    out_len = 0;
    out[0] = '\0';
    motd_show(&sh);
    return out;
}

TEST(the_file_is_shown) {
    put("Back at noon.\nBe kind.\n", 23);
    CHECK(!strcmp(shown(), "Back at noon.\nBe kind.\n"));
    put("no newline", 10);                              // the prompt still starts a line
    CHECK(!strcmp(shown(), "no newline\n"));
}

TEST(nothing_to_show_is_silent) {
    fresh();
    CHECK(!strcmp(shown(), ""));                        // no file, no directory
    put("", 0);
    CHECK(!strcmp(shown(), ""));                        // empty
    put("hi\n", 3);
    card = false;
    CHECK(!strcmp(shown(), ""));                        // no card
    fresh();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, MOTD_PATH), FS_OK);
    CHECK(!strcmp(shown(), ""));                        // a directory by the name
}

TEST(it_is_read_as_the_user) {
    put("for root\n", 9);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, MOTD_PATH, 0600), FS_OK);
    CHECK(!strcmp(shown(), ""));
    who = &FS_ROOT;
    CHECK(!strcmp(shown(), "for root\n"));
}

TEST(a_long_file_is_cut) {
    static char text[3000];
    memset(text, 'x', sizeof(text));
    put(text, MOTD_MAX);                                // exactly what fits: whole
    CHECK_EQ(strlen(shown()), (size_t)MOTD_MAX + 1);
    CHECK(!strstr(out, "cut here"));
    text[99] = '\n';
    text[MOTD_MAX - 50] = '\n';
    put(text, sizeof(text));                            // after its last whole line
    shown();
    CHECK_EQ(strlen(out), MOTD_MAX - 49 + strlen(CUT));
    CHECK(!strcmp(out + MOTD_MAX - 49, CUT));
    memset(text, 'x', sizeof(text));
    put(text, sizeof(text));                            // one long line: what was read of it
    shown();
    CHECK_EQ(strlen(out), MOTD_MAX + 1 + strlen(CUT));
    CHECK(!strcmp(out + MOTD_MAX, "\n" CUT));
}

int main(void) {
    RUN(the_file_is_shown);
    RUN(nothing_to_show_is_silent);
    RUN(it_is_read_as_the_user);
    RUN(a_long_file_is_cut);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
