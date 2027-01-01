// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card prepared elsewhere, with a boot script that is root's there, adopted with `sd adopt` (src/files/owners.c), and then the
// board's boot (src/script/script_host.c): nothing of the card's starts as root until root switched it on.

#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "files/cardkey.h"
#include "files/owners.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "lua_service/fake_core1.h"
#include "lua_service/service_stubs.h"
#include "script/script_host.h"
#include "test.h"

#define AUTORUN "/var/lua/autorun.lua"
static const uint8_t OURS[CARDKEY_OWNERS_ID_LEN] = {1, 2, 3}, THEIRS[CARDKEY_OWNERS_ID_LEN] = {9, 8, 7};
static const owners_user_t ann = {.name = "ann", .uid = 1000};

static bool zeros(uint8_t *out, size_t n) {
    memset(out, 0, n);
    return true;
}

// The boot comes once in a process. switched_on: root has marked the script since; lost: the card's id was unreadable.
static void adopt_and_boot(bool switched_on, bool lost) {
    stub_reset();
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fake_core1_reset(zeros);
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, NULL, 0), FS_OK);
    CHECK_EQ(fs_mem_put(AUTORUN, "x", 1), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, AUTORUN, 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, AUTORUN, 0755), FS_OK);
    CHECK_EQ(owners_write(THEIRS), FS_OK);
    fs_unmount();
    CHECK_EQ(fs_mount(NULL, NULL, NULL), FS_MOUNTED);
    CHECK_EQ(owners_mount(OURS, &ann, 1, NULL, NULL), FS_OWNERS_OTHER);
    if (lost)
        CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/owners"), FS_OK);
    CHECK_EQ((lost ? owners_adopt_lost : owners_adopt)(&FS_ROOT, OURS, &ann, 1, NULL, NULL, NULL, NULL), OWNERS_ADOPT_DONE);
    if (switched_on)
        CHECK_EQ(fs_set_mode(&FS_ROOT, AUTORUN, 0755), FS_OK);
    // The restart: the card mounted again, now ours, and the boot's turns.
    fs_unmount();
    CHECK_EQ(fs_mount(NULL, NULL, NULL), FS_MOUNTED);
    CHECK_EQ(owners_mount(OURS, &ann, 1, NULL, NULL), FS_OWNERS_OURS);
    char todo[SCRIPT_BOOT_TODO] = "";
    CHECK(!!script_host_boot_refused(todo, sizeof(todo)) == !switched_on);
    CHECK(switched_on || strstr(todo, "'chmod +x'"));
    for (int i = 0; i < 3; i++)
        script_host_poll(true), stub_pass_us(2000000);
    CHECK(script_host_running() == switched_on);
    CHECK(!!strstr(stub_log_end, "not started: it isn't marked to run") == !switched_on);
}

TEST(an_adopted_cards_boot_script_waits_for_root) {
    for (int how = 0; how < 4; how++) {
        fflush(NULL);
        pid_t child = fork();
        if (!child) {
            int before = test_failures;
            adopt_and_boot(how & 1, how & 2);
            fflush(NULL);
            _exit(test_failures != before);
        }
        int status = 1;
        CHECK(child > 0 && waitpid(child, &status, 0) == child);
        CHECK_EQ(status, 0);
    }
}

TEST_MAIN(RUN(an_adopted_cards_boot_script_waits_for_root);)
