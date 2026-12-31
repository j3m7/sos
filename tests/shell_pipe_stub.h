// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Weak stand-ins for the shell's message and pipe calls (shell.h; docs/design/binary-pipes.md),
// for tests whose fake shell has a shell_write() and no use for pipes: messages are written as
// output, nothing is ever piped in, and a failure is forgotten. A test that cares defines its
// own (strong) versions. Include once per test program, in the file with the fake shell; a file
// that defines its own messages and failures (shell_ewrite, shell_eprintf, shell_job_failed)
// defines SHELL_PIPE_STUB_OWN_MESSAGES before including it (and SHELL_PIPE_STUB_OWN_FILE_MARKS
// for shell_file_mark and shell_file_skip).

#ifndef SOS_TESTS_SHELL_PIPE_STUB_H
#define SOS_TESTS_SHELL_PIPE_STUB_H

#include <stdarg.h>
#include <stdio.h>

#include "shell/shell.h"

#ifndef SHELL_PIPE_STUB_OWN_MESSAGES
__attribute__((weak)) void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);
}

__attribute__((weak)) void shell_eprintf(shell_t *s, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_ewrite(s, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

__attribute__((weak)) void shell_job_failed(shell_t *s) {
    (void)s;
}
#endif

// A file form's marks (shell.h): no stages here to tell. A file with its own defines
// SHELL_PIPE_STUB_OWN_FILE_MARKS.
#ifndef SHELL_PIPE_STUB_OWN_FILE_MARKS
__attribute__((weak)) void shell_file_mark(shell_t *s, const char *name, bool many) {
    (void)s;
    (void)name;
    (void)many;
}

__attribute__((weak)) bool shell_file_skip(shell_t *s) {
    (void)s;
    return false;
}
#endif

// A file that pipes something in defines both and SHELL_PIPE_STUB_OWN_INPUT.
#ifndef SHELL_PIPE_STUB_OWN_INPUT
__attribute__((weak)) int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    (void)buf;
    (void)len;
    return SHELL_IN_END;
}

__attribute__((weak)) bool shell_input_piped(const shell_t *s) {
    (void)s;
    return false;
}
#endif

// A file whose fake shell knows defines its own and SHELL_PIPE_STUB_OWN_PIPED.
#ifndef SHELL_PIPE_STUB_OWN_PIPED
__attribute__((weak)) bool shell_errors_kept(shell_t *sh) { (void)sh; return false; }
__attribute__((weak)) bool shell_output_piped(const shell_t *s) {
    (void)s;
    return false;
}
#endif

__attribute__((weak)) const shell_cmd_t *const *shell_command_tables(const shell_t *s) {
    (void)s;
    return NULL;
}

__attribute__((weak)) const shell_cmd_t *const *shell_all_tables(void) {
    return NULL;
}

#endif
