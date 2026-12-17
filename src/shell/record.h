// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The record of changes (docs/design/users.md §8.4), for code that has no shell to name: the SFTP
// server's root writes. A shell's commands use shell_log_change() (shell.h), which is this with
// the shell's own account of who it is. Header only: it needs log_msg() and nothing else, so
// the SSH server can use it where record.c is not linked.

#ifndef SOS_SHELL_RECORD_H
#define SOS_SHELL_RECORD_H

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/log.h"

// What of a log line is the message: the line holds LOG_LINE_MAX bytes, with the time and the
// "warning: " style prefix in front (log.c); the rest is kept for the message with its tail.
#define RECORD_MAX (LOG_LINE_MAX - 16)

// Log "<message>, by <by>" to the auth facility at NOTICE. `by` is who made the change: the user,
// then the key and address if there are any ("alice (SHA256:... laptop) from 192.168.1.5") or
// "root on the console". One line when it fits the log's line; if not, and who is short (the
// console), the message is cut; else two lines next to each other: the message with the user
// alone, then who, whole, with the start of the message to say what it was about; both lines
// carry the same tag (#1a2). The tail is never the part that is cut, and what matters most in a
// message goes first (the callers' order), since the end of a long one is what gives way.
static inline void record_change(const char *by, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static inline void record_change(const char *by, const char *fmt, ...) {
    char body[LOG_LINE_MAX + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    size_t tail = strlen(", by ") + strlen(by);
    if (strlen(body) + tail <= RECORD_MAX) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "%s, by %s", body, by);
        return;
    }
    if (tail <= 40) {                       // a short tail ("on the console"): the body gives way
        memcpy(body + RECORD_MAX - tail - 3, "...", 4);
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "%s, by %s", body, by);
        return;
    }
    char user[24];                          // the first word of `by`
    size_t u = strcspn(by, " ");
    snprintf(user, sizeof(user), "%.*s", (int)(u < sizeof(user) - 1 ? u : sizeof(user) - 1), by);
    // Both lines carry the same short tag, from the whole record (so two records differ): the
    // second line is the first's, however the log is read.
    unsigned h = 2166136261u;
    for (const char *c = by; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    for (const char *c = body; *c; c++)
        h = (h ^ (unsigned char)*c) * 16777619u;
    char tag[8], more[48];
    snprintf(tag, sizeof(tag), "#%03x", (h >> 8) & 0xfffu);
    snprintf(more, sizeof(more), " (key and address on the next line, %s)", tag);
    // The second line: who, whole, then as much of the message's start as there is room for.
    char start[RECORD_MAX + 1] = "";
    size_t room = RECORD_MAX > strlen(by) + 11 ? RECORD_MAX - strlen(by) - 11 : 0;   // "#abc by ...: "
    if (room > 12) {
        size_t n = strlen(body) < room - 3 ? strlen(body) : room - 3;
        memcpy(start, body, n);
        memcpy(start + n, "...", 4);
    }
    // The first line: the message, cut to leave the user.
    size_t keep = RECORD_MAX - strlen(", by ") - strlen(user) - strlen(more);
    if (strlen(body) > keep)
        memcpy(body + keep - 3, "...", 4);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "%s, by %s%s", body, user, more);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "%s by %s%s%s", tag, by, start[0] ? ": " : "", start);
}

#endif
