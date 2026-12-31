// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/rootalone.c: a yes only for a file that nobody but root can change, or put another in the place of.

#include "files/rootalone.h"
#include "fs/fs_mem.h"
#include "test.h"

static fs_file_t f;
static fs_stat_t st;

static void fresh(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/lib"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/lib/a"), FS_OK);
    CHECK_EQ(fs_mem_put("/lib/a/x", "one", 3), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/lib/a/x", 0755), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/lib/a/x", FS_O_READ), FS_OK);
}

// An open file keeps its owner, so it is closed for the change.
static void owned(const char *path, uint16_t uid, uint16_t gid) {
    fresh();
    fs_close(&f);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, uid, gid), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/lib/a/x", FS_O_READ), FS_OK);
}

static bool asks(const char *path) {
    bool yes = files_root_alone(&f, path, &st);
    fs_close(&f);
    return yes;
}

TEST(roots_file) {
    fresh();
    CHECK(asks("/lib/a/x"));
    CHECK_EQ(st.size, 3);
    fresh();                            // only root may look in there, and SOS does
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/lib/a", 0700), FS_OK);
    CHECK(asks("/lib/a/x"));
}

TEST(each_step_of_the_path) {
    static const char *const steps[] = { "/", "/lib", "/lib/a", "/lib/a/x" };
    static const unsigned modes[] = { 0775, 0757, 01777, 0720, 0702 };
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned m = 0; m < 5; m++) {
            fresh();
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, steps[i], modes[m]), FS_OK);
            CHECK(!asks("/lib/a/x"));
        }
        owned(steps[i], 1000, 0);
        CHECK(!asks("/lib/a/x"));
        owned(steps[i], 0, 1000);       // its group is anybody's: it can't write
        CHECK(asks("/lib/a/x"));
    }
}

TEST(paths_that_are_not_plain) {
    static const char *const paths[] = { "lib/a/x", "", "/lib/../lib/a/x", "/lib/./a/x", "/lib//a/x", "/lib/a", "/lib/a/y" };
    for (unsigned i = 0; i < sizeof paths / sizeof *paths; i++) {
        fresh();
        CHECK(!asks(paths[i]));
    }
    static char deep[400] = "/lib/a/x";
    memset(deep + 8, 'x', 300);
    fresh();
    CHECK(!asks(deep));
}

// The open file has gone, and another of root's has its name.
TEST(another_file_under_the_name) {
    fresh();
    CHECK_EQ(fs_mem_put("/lib/a/y", "two", 3), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/lib/a/y", 0755), FS_OK);
    CHECK(!asks("/lib/a/y"));
}

TEST(looks_that_fail) {
    static const fs_mem_op_t op[] = { FS_MEM_FSTAT, FS_MEM_STAT };
    for (unsigned o = 0; o < 2; o++)
        for (unsigned nth = 1; nth <= (o ? 4u : 1u); nth++) {
            fresh();
            fs_mem_fail(op[o], nth, FS_IO);
            CHECK(!asks("/lib/a/x"));
        }
}

TEST_MAIN(
    RUN(roots_file);
    RUN(each_step_of_the_path);
    RUN(paths_that_are_not_plain);
    RUN(another_file_under_the_name);
    RUN(looks_that_fail);
)
