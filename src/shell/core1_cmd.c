// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "shell/core1_cmd.h"

#include <stdlib.h>
#include <string.h>

#include "core/core1.h"
#include "core/core1_clear.h"
#include "core/core1_places.h"
#include "core/core1_user.h"
#ifdef SOS_BOX_TEST
#if SOS_HAVE_FILES
#include "files/unz_wrong.h"
#endif
#include "native/box.h"
#include "native/box_user.h"
#endif

#if defined(CORE1_USER) && defined(SOS_BOX_TEST)
// Test builds: `core1 user`, what the last task without privilege cost; `core1 user <program>`, a
// test program in that box (native/box_user.h); `core1 user list`, their names.
static void user_command(shell_t *sh, int argc, char **argv) {
    if (argc == 1 && !strcmp(argv[0], "list")) {
        box_user_list(sh);
        return;
    }
    if (argc == 1 && box_user_command(sh, argv[0]))
        return;
    if (argc) {
        shell_eprintf(sh, "usage: core1 user [list|<program>]\n");
        shell_job_misused(sh);
        return;
    }
    const core1_user_stats_t *s = &core1_user_last;
    shell_printf(sh, "the last task without privilege: %lu calls, %lu ticks and %lu skipped, its arena cleared in %lu us\n",
                 (unsigned long)s->calls, (unsigned long)s->ticks, (unsigned long)s->ticks_skipped,
                 (unsigned long)s->clear_us);
}
#endif

void core1_command(shell_t *sh, int argc, char **argv) {
#ifdef SOS_BOX_TEST
    if (argc > 1 && !strcmp(argv[1], "box")) {
        box_command(sh, argc - 2, argv + 2);
        return;
    }
#endif
#if defined(CORE1_USER) && defined(SOS_BOX_TEST)
    if (argc > 1 && !strcmp(argv[1], "user")) {
        user_command(sh, argc - 2, argv + 2);
        return;
    }
#endif
#if defined(CORE1_USER) && defined(SOS_BOX_TEST) && SOS_HAVE_FILES
    if (argc == 3 && !strcmp(argv[1], "unpack") && unz_wrong_set(argv[2]))      // the decoder for the next commands
        return;
    if (argc == 2 && !strcmp(argv[1], "unpack")) {
        for (const unz_wrong_t *w = unz_wrongs; w->name; w++)
            shell_printf(sh, "%s ", w->name);
        shell_printf(sh, "right\n");
        return;
    }
#endif
#if defined(CORE1_USER) && defined(SOS_BOX_TEST)
    static const char *const clears[] = {"as-it-is", "after-a-fill", "without-the-drop"};     // core1_clear_test_t
    if (argc == 3 && !strcmp(argv[1], "clear")) {
        for (unsigned i = 0; i < sizeof clears / sizeof *clears; i++)
            if (!strcmp(argv[2], clears[i])) {
                core1_clear_test = (core1_clear_test_t)i;
                return;
            }
    }
#endif
#if defined(SOS_TEST_COMMANDS) && defined(CORE1_MPU)
    if (argc == 2 && !strcmp(argv[1], "places")) {      // for tools/board/beside.py
        core1_part_t part;
        for (unsigned i = 0; i < CORE1_PLACES; i++)
            for (unsigned n = 0; n < CORE1_PARTS; n++)
                if (core1_place_part(i, n, &part))
                    shell_printf(sh, "%lu %s %08lx %08lx\n", (unsigned long)part.id, part.name, (unsigned long)part.at.start,
                                 (unsigned long)part.at.end);
        return;
    }
#endif
#ifdef SOS_TEST_COMMANDS
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "arena")) {    // where in the cache the next arenas start
        uint32_t at = argc == 3 ? (uint32_t)strtoul(argv[2], NULL, 0) : core1_arena_start;
        if (at >= CORE1_ARENA_WAY || at % CORE1_MEM_ALIGN) {
            shell_eprintf(sh, "core1 arena: a multiple of %u below %u\n", CORE1_MEM_ALIGN, CORE1_ARENA_WAY);
            shell_job_failed(sh);
            return;
        }
        core1_arena_start = at;
        shell_printf(sh, "arenas in PSRAM start at %lu of each %u bytes\n", (unsigned long)at, CORE1_ARENA_WAY);
        return;
    }
    if (argc == 3 && !strcmp(argv[1], "aside") && (!strcmp(argv[2], "sram") || !strcmp(argv[2], "psram"))) {
        core1_aside_sram = argv[2][0] == 's';       // for the programs started from now on
        return;
    }
    if (argc == 2 && !strcmp(argv[1], "resets")) {
        unsigned no_limit, n = core1_resets(&no_limit);
        shell_printf(sh, "core 1 was reset %u times since boot, parking left out; %u tasks began without a stack limit\n", n,
                     no_limit);
        return;
    }
#endif
    (void)argc, (void)argv;
    shell_eprintf(sh, "usage: core1 resets|places|arena|aside|box|user|unpack|clear  (testing; what runs: 'ps')\n");
    shell_job_misused(sh);
}
