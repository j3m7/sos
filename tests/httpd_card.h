// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card and the users behind the web server's tests: alice and bob, each with a home and a
// public_html, and root's /var/www.

#ifndef SOS_TESTS_HTTPD_CARD_H
#define SOS_TESTS_HTTPD_CARD_H

#include <stdio.h>
#include <string.h>

#include "files/files.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "shell/shell.h"

#define ALICE_UID 1000
#define BOB_UID 1001

static const fs_cred_t card_creds[] = {{.uid = ALICE_UID, .gid = ALICE_UID},
                                       {.uid = BOB_UID, .gid = BOB_UID}};
static int card_alice = ALICE_UID;      // alice's uid now: another after `user del` and `user add`
static bool card_no_record;             // the table of credentials is full

int files_user_uid(const char *name) {
    return !strcmp(name, "root") ? 0 : !strcmp(name, "alice") ? card_alice
           : !strcmp(name, "bob") ? BOB_UID : -1;
}
const fs_cred_t *files_cred_own(uint16_t uid) {
    return card_no_record || uid < ALICE_UID || uid > BOB_UID ? NULL : &card_creds[uid - ALICE_UID];
}

static void card_own(const char *path, uint16_t uid, unsigned mode) {
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, uid, uid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, mode), FS_OK);
}
static void card_dir(const char *path, uint16_t uid, unsigned mode) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    card_own(path, uid, mode);
}
static void card_file(const char *path, const char *text, uint16_t uid, unsigned mode) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    card_own(path, uid, mode);
}

static void card_new(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    card_no_record = false;
    card_alice = ALICE_UID;
    card_own("/", 0, 0755);
    card_dir("/home", 0, 0755);
    card_dir("/var", 0, 0755);
    card_dir("/var/www", 0, 0755);
    card_file("/var/www/index.html", "system", 0, 0644);
    card_dir("/home/alice", ALICE_UID, 0700);
    card_dir("/home/alice/public_html", ALICE_UID, 0755);
    card_file("/home/alice/public_html/index.html", "alice's", ALICE_UID, 0644);
    card_file("/home/alice/public_html/vlm.json", "{\"a\":1}", ALICE_UID, 0644);
    card_dir("/home/alice/public_html/plots", ALICE_UID, 0755);
    card_file("/home/alice/public_html/plots/a.txt", "plot a", ALICE_UID, 0644);
    card_file("/home/alice/secret", "secret", ALICE_UID, 0644);
    card_dir("/home/bob", BOB_UID, 0700);
}

#endif
