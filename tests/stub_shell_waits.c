// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's room wait (shell/shell.h, wake-on-event.md §3.4) for tests that link a command
// without shell_core.c: room as the test's own shell_write_space() says, and no wait. Weak, so a
// test that keeps its own wins.
#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

__attribute__((weak)) bool shell_has_room(shell_t *sh, int need) {
    return shell_write_space(sh) >= need;
}

__attribute__((weak)) bool shell_job_room(shell_t *sh, int need) {
    return shell_write_space(sh) >= need;
}

__attribute__((weak)) void shell_job_wait_room(shell_t *sh, uint64_t until_us) {
    (void)sh;
    (void)until_us;
}

__attribute__((weak)) uint64_t shell_now_us(void) {
    return 0;
}
