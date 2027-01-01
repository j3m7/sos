// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/maystart.c: who passes the gate starts any program; everybody with a name one that root installed, by its name.

#include "files/maystart.h"
#include "files/stage.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"
#include "test.h"

static bool gate_open, no_gate;
static fs_err_t gate_why;
static const stage_gate_t gate = { "native", "/sys/bin/native", 0700 };
const stage_gate_t *stage_gate_find(const char *name) { return no_gate || strcmp(name, "native") ? NULL : &gate; }
bool stage_gate_allows(const fs_cred_t *who, const stage_gate_t *g, fs_err_t *why) {
    (void)who, (void)g;
    *why = gate_why;
    return gate_open;
}

static fs_cred_t ann;

static void put(const char *path, unsigned mode) {
    CHECK_EQ(fs_mem_put(path, "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, mode), FS_OK);
}

static void fresh(void) {
    static const char *const dirs[] = { "/var", "/var/bin", "/var/bin/sub", "/var/binx", "/home", "/home/ann" };
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_set_card_owners(FS_OWNERS_OURS);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++)
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, dirs[i]), FS_OK);
    put("/var/bin/irc", 0755);
    ann = FS_USER;
    ann.uid = 1000;
    gate_open = no_gate = false;
    gate_why = FS_OK;
}

static fs_err_t said;
static bool may(const fs_cred_t *who, bool by_name, const char *file, const char *path) {
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, file, FS_O_READ), FS_OK);
    bool yes = native_may_start(who, by_name, &f, path, &said);
    fs_close(&f);
    return yes;
}
static bool ann_may(const char *path) { return may(&ann, true, path, path); }

TEST(an_installed_program_by_its_name) {
    fresh();
    CHECK(ann_may("/var/bin/irc"));
    CHECK(!may(&ann, false, "/var/bin/irc", "/var/bin/irc"));   // `native /var/bin/irc`: the gate's alone
    CHECK_EQ(said, FS_OK);
    CHECK(!native_may_start(&ann, true, NULL, "/var/bin/irc", &said));
    CHECK(!native_may_start(&ann, true, NULL, NULL, &said));
    no_gate = true;                         // a firmware without one: installed is installed
    CHECK(ann_may("/var/bin/irc"));
    CHECK(!may(&ann, false, "/var/bin/irc", "/var/bin/irc"));
    CHECK_EQ(said, FS_NOENT);
}

TEST(the_gate_lets_through_whatever_it_is) {
    fresh();
    put("/home/ann/x", 0777);
    CHECK(!ann_may("/home/ann/x"));
    gate_why = FS_IO;
    CHECK(!ann_may("/home/ann/x"));
    CHECK_EQ(said, FS_IO);                  // the gate's reason
    gate_why = FS_OK;
    gate_open = true;
    CHECK(ann_may("/home/ann/x") && may(&ann, false, "/home/ann/x", "/home/ann/x"));
    CHECK(may(&FS_USER, false, "/home/ann/x", "/home/ann/x"));
}

TEST(nobody_has_the_gate_only) {
    fresh();
    CHECK_EQ(FS_USER.uid, SHELL_UID_NOBODY);
    CHECK(!may(&FS_USER, true, "/var/bin/irc", "/var/bin/irc"));
    gate_open = true;
    CHECK(may(&FS_USER, true, "/var/bin/irc", "/var/bin/irc"));
}

TEST(only_what_is_in_that_directory) {
    fresh();
    static const char *const other[] = { "/var/bin/sub/irc", "/var/binx/irc", "/var/irc", "/irc", "/home/ann/irc" };
    for (size_t i = 0; i < sizeof other / sizeof *other; i++) {
        put(other[i], 0755);
        CHECK(!ann_may(other[i]));
    }
    static const char *const odd[] = { "/var/bin/", "/var/bin", "/var/bin/../bin/irc", "/var/bin//irc", "var/bin/irc", "/var/bin/..", "" };
    for (size_t i = 0; i < sizeof odd / sizeof *odd; i++)
        CHECK(!may(&ann, true, "/var/bin/irc", odd[i]));
    put("/var/bin/mail", 0755);             // another of root's has the name now
    CHECK(!may(&ann, true, "/var/bin/irc", "/var/bin/mail"));
}

TEST(only_what_root_alone_can_change) {
    static const char *const steps[] = { "/", "/var", "/var/bin", "/var/bin/irc" };
    static const unsigned modes[] = { 0775, 0757, 01777 };
    for (size_t i = 0; i < 4; i++) {
        for (size_t m = 0; m < 3; m++) {
            fresh();
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, steps[i], modes[m]), FS_OK);
            CHECK(!ann_may("/var/bin/irc"));
        }
        fresh();
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, steps[i], 1000, 1000), FS_OK);
        CHECK(!ann_may("/var/bin/irc"));
    }
}

TEST(only_from_a_card_of_this_configuration) {
    static const fs_owners_t owners[] = { FS_OWNERS_NONE, FS_OWNERS_OTHER };
    for (size_t i = 0; i < 2; i++) {
        fresh();
        fs_set_card_owners(owners[i]);
        CHECK(!ann_may("/var/bin/irc"));
    }
}

TEST_MAIN(
    RUN(an_installed_program_by_its_name);
    RUN(the_gate_lets_through_whatever_it_is);
    RUN(nobody_has_the_gate_only);
    RUN(only_what_is_in_that_directory);
    RUN(only_what_root_alone_can_change);
    RUN(only_from_a_card_of_this_configuration);
)
