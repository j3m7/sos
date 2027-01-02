// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What make asks of SOS (make.h), by a program's calls. SOS runs a line (SOS_CALL_RUN, docs/design/program-lines.md) only for a program that
// is linked with -runs-lines.

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "files/files.h"
#include "fs/fs.h"
#include "make.h"
#include "native/abi.h"
#include "net/progconn_abi.h"

static int call4(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r3 __asm__("r3") = (int)d;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return r0;
}

static int call(int number, uintptr_t a, uintptr_t b, uintptr_t c) { return call4(number, a, b, c, 0); }

static int status(const char *path, sos_stat_t *st) {
    memset(st, 0, sizeof *st);
    return call4(SOS_CALL_STAT, (uintptr_t)path, strlen(path), (uintptr_t)st, sizeof *st);
}

static const char *said_of(int err) { return err == EBUSY ? "in use by another command" : strerror(err); }

const char *os_cwd(void) {
    static char cwd[PATH_MOST];
    return getcwd(cwd, sizeof cwd);
}

uint32_t os_card(void) {
    sos_stat_t st;
    return status("/", &st) < 0 ? 0 : st.card;
}

const char *os_look(const char *path, make_stat_t *to) {
    sos_stat_t st;
    *to = (make_stat_t){ 0 };
    const int r = status(path, &st);
    if (r < 0)
        return r == -SOS_ENOENT || r == -SOS_ENOTDIR ? NULL : said_of(-r);
    *to = (make_stat_t){ .exists = true, .is_file = (st.mode & 0170000u) == SOS_S_IFREG, .ino = st.ino, .gen = st.gen, .size = st.size,
                         .mtime = { st.mtime, st.mtime_nsec } };
    return NULL;
}

// For files/untrusted.c, the firmware's rule on what others can change.
fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *to) {
    (void)who;
    sos_stat_t st;
    const int r = status(path, &st);
    memset(to, 0, sizeof *to);
    if (r < 0)
        return r == -SOS_ENOENT ? FS_NOENT : r == -SOS_ENOTDIR ? FS_NOPATH : FS_IO;
    to->kind = (st.mode & 0170000u) == SOS_S_IFDIR ? FS_KIND_DIR : FS_KIND_FILE;
    to->mode = (uint16_t)(st.mode & 07777u);
    to->uid = (uint16_t)st.uid;
    return FS_OK;
}

// Root's make doesn't read what others can change: its lines would run with root's rights. NULL, or that. Who passes this has no one but root
// who could put another file there before it is opened.
static const char *others_can_change(const char *path) {
    static char said[240];
    char at[PATH_MOST];
    const char *user = getenv("USER");          // SOS's own word, which is before any that the user set
    const char *why = user && strcmp(user, "root") ? NULL : files_untrusted_why(NULL, 0, path, at, sizeof at);
    if (!why)
        return NULL;
    int n = snprintf(said, sizeof said, "%s: root's make doesn't read it. Build as a user", why);
    if (!strcmp(at, path))
        snprintf(said + n, sizeof said - (size_t)n, "; or first 'chown root' and 'chmod go-w' it");
    return said;
}

const char *os_load(const char *path, size_t max, char **text, size_t *len) {
    const char *why = others_can_change(path);
    if (why)
        return why;
    FILE *f = fopen(path, "r");
    if (!f)
        return said_of(errno);
    char *p = malloc(max + 2);
    *len = p ? fread(p, 1, max + 1, f) : 0;
    why = !p ? "out of memory" : ferror(f) ? said_of(errno) : *len > max ? "too large for a Makefile" : NULL;
    fclose(f);
    if (why)
        free(p);
    else
        *text = p;
    return why;
}

make_rm_t os_remove(const char *path, const char **why) {
    if (!unlink(path))
        return MAKE_GONE;
    *why = said_of(errno);
    return errno == EBUSY ? MAKE_BUSY : MAKE_KEPT;
}

bool os_now(fs_time_t *t) {
    int64_t us = 0;
    const int r = call(SOS_CALL_TIME, (uintptr_t)&us, 0, 0);
    *t = (fs_time_t){ .sec = us / 1000000, .nsec = (uint32_t)(us % 1000000) * 1000 };
    return r >= 0;
}

uint64_t os_us(void) {
    int64_t us = 0;
    call(SOS_CALL_CLOCK, (uintptr_t)&us, 0, 0);
    return (uint64_t)us;
}

void os_wait(uint32_t us) { call(SOS_CALL_SLEEP, us, 0, 0); }

static sos_run_t run = { .bytes = sizeof run, .flags = SOS_RUN_THROUGH };

// SOS says no to an empty line, and before that whether it would run any.
const char *os_may_run(void) {
    const int r = call(SOS_CALL_RUN, (uintptr_t)&run, sizeof run, 0);
    return r == -SOS_EPERM ? "a recipe can't run make" : r == -SOS_EINVAL ? NULL
         : r == -SOS_ENOTTY || r == -SOS_ENOSYS ? "this SOS is too old for it" : said_of(-r);
}

bool os_left(void) {
    memset(run.line, 0, sizeof run.line);
    return call(SOS_CALL_RUN, (uintptr_t)&run, sizeof run, 0) == -SOS_ENOTTY;
}

make_line_t os_line(const char *line, const char **why) {
    static sos_run_info_t is;
    static bool ran;
    strncpy(run.line, line, sizeof run.line - 1);       // zeros to the end: nothing of the last one
    int r = call(SOS_CALL_RUN, (uintptr_t)&run, sizeof run, 0);
    if (r == -SOS_ENOTTY && ran)                    // the shell has gone on without make between two lines
        return LINE_STOPPED;
    if (r < 0) {
        *why = said_of(-r);
        return LINE_ENDED;
    }
    ran = true;
    do {
        sos_poll_t wait = { SOS_POLL_LINE, SOS_POLL_READ, 0 };
        call(SOS_CALL_POLL, (uintptr_t)&wait, 1, SOS_POLL_FOREVER);
        r = call(SOS_CALL_RUN_INFO, SOS_RUN_HANDLE, (uintptr_t)&is, sizeof is);
    } while (r >= 0 && is.state == SOS_RUN_GOES_ON);
    call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, 0);
    *why = r < 0 ? said_of(-r) : is.why;
    return r < 0 ? LINE_ENDED : is.state == SOS_RUN_STOPPED ? LINE_STOPPED
         : is.state != SOS_RUN_OVER ? is.flags & SOS_RUN_UNBEGUN ? LINE_BAD : LINE_ENDED
         : is.flags & SOS_RUN_FAILED ? LINE_FAILED : LINE_DONE;
}

void os_log(const char *fmt, ...) {
    char text[SOS_LOG_TEXT + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    call(SOS_CALL_LOG, (uintptr_t)text, strlen(text), 0);
}

void os_say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

// In the order it was said in, where both go to one place.
void os_complain(const char *fmt, ...) {
    va_list ap;
    fflush(stdout);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

bool os_said(void) { return !fflush(stdout) && !ferror(stdout); }

int main(int argc, char **argv) { return make_main(argc, argv); }
