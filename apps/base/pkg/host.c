// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pkg as a program: what its sources ask of the shell besides what tar's do (apps/tar/host.c, apps/tar/card.c, both built with PKG).
// Its connections are http's (apps/http/conn.c).
//
// A stop is SOS's: the program ends where it is, and the next run finishes or undoes what was begun (pkgarea.h), as after a power cut.

#include "pkg/host.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "apps/http/conn.h"
#include "apps/tar/host.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "edit/taskscreen_abi.h"
#include "files/files.h"
#include "native/abi.h"
#include "net/progconn_abi.h"
#include "pkg/pkghost.h"
#include "shell/shell.h"

// --- who runs it: SOS says it in the environment, and judges every call by what it knows itself ---

static fs_cred_t me;

void pkg_begin(shell_t *sh) {
    static const shell_io_t io = { .name = "program" };
    const char *user = getenv("USER");
    snprintf(sh->login_user, sizeof sh->login_user, "%s", user ? user : "");
    sh->login_uid = me.uid = strcmp(sh->login_user, "root") ? 1 : SHELL_UID_ROOT;      // 1: somebody else
    sh->io = &io;
}

const fs_cred_t *files_cred(const shell_t *sh) { (void)sh; return &me; }

void files_home_dir(uint16_t uid, const char *name, char *out, size_t cap) {
    (void)uid, (void)name;
    const char *home = getenv("HOME");      // none: no directory of theirs
    snprintf(out, cap, "%s", home && strlen(home) < cap ? home : "/");
}

void shell_refuse_root(shell_t *sh, const char *what) {
    shell_eprintf(sh, "%s: needs root (sudo %s)\n", what, what);
    shell_job_failed(sh);
}

files_card_t files_card(void) { return 0; }     // files_card_changed() is about the one it began on

// files.c's.
fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self) {
    char dir[SOS_PATH_LONG + 1];
    size_t len = strlen(path);
    if (path[0] != '/' || len >= sizeof dir)
        return FS_INVAL;
    for (size_t i = 1; i <= len; i++) {
        if (path[i] != '/' && (path[i] || !self))
            continue;
        memcpy(dir, path, i);
        dir[i] = '\0';
        fs_stat_t st;
        fs_err_t err = fs_mkdir(who, dir);
        if (err == FS_EXIST && fs_stat(who, dir, &st) == FS_OK && st.kind != FS_KIND_DIR)
            return err;                 // a file in the way
        if (err != FS_OK && err != FS_EXIST)
            return err;
    }
    return FS_OK;
}

uint64_t fs_dir_size(const fs_dir_t *d) { (void)d; return 0; }      // for `du`, which walks with the same files/walk.c

// --- the log: SOS writes the program's name before it and the user's behind it. An older SOS has no such call: no entry, then ---

void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    (void)sh;
    char text[SOS_LOG_TEXT + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    sos(SOS_CALL_LOG, (uintptr_t)text, strlen(text), 0, 0);
}

// --- memory ---

void *heap_realloc(heap_tag_t tag, void *p, size_t n) { (void)tag; return realloc(p, n); }
void *heap_realloc_in(heap_tag_t tag, heap_class_t where, void *p, size_t n) { (void)tag, (void)where; return realloc(p, n); }
char *heap_strdup(heap_tag_t tag, const char *s) { (void)tag; return strdup(s); }
bool log_quota_take(log_quota_t *q, unsigned per_sec) { (void)q, (void)per_sec; return false; }
unsigned log_quota_dropped(log_quota_t *q) { (void)q; return 0; }

// wolfCrypt's, without its wc_port.c and memory.c.
void *wolfSSL_Malloc(size_t n) { return malloc(n); }
void wolfSSL_Free(void *p) { free(p); }
void *wolfSSL_Realloc(void *p, size_t n) { return realloc(p, n); }
void wc_ForceZero(void *p, size_t n) {
    for (volatile unsigned char *q = p; n; n--)
        *q++ = 0;
}
void wc_BarrierDataSink(void *p) { (void)p; }

// --- waiting ---

void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until) {
    (void)sh;
    host_flush();
    clock_fresh();
    uint64_t now = time_us_64(), left = until > now ? until - now : 1000;
    if (classes & WAKE_NET)
        conn_wait((uint32_t)(left / 1000) + 1);
    else                                // for a file somebody reads
        sos(SOS_CALL_SLEEP, left < 100000 ? (uintptr_t)left : 100000, 0, 0, 0);
    clock_fresh();
}

const char *pkg_key_random(void *to, size_t len) {
    for (size_t at = 0; at < len;) {
        int n = sos(SOS_CALL_RANDOM_KEY, (uintptr_t)to + at, len - at, 0, 0);
        if (n == -SOS_ENOSYS)
            return "this SOS is too old for it";
        if (n <= 0)
            return "a check of this board failed, see 'health'";
        at += (size_t)n;
    }
    return NULL;
}

// --- questions ---

// A line that isn't shown, on a screen of its own: a program can't hide what is typed elsewhere. False: none, and *why says it.
static bool hidden(const char *prompt, char *line, size_t room, const char **why) {
    uint16_t size[2];
    uint32_t keys[1 + 16];
    int r = sos(SOS_CALL_SCREEN_OPEN, (uintptr_t)size, sizeof size, 0, 0);
    *why = r == -SOS_ENOTTY ? "a passphrase is typed on a terminal, and there is none" : r < 0 ? "no screen to type a passphrase on" : NULL;
    if (r < 0)
        return false;
    static const char help[] = "What you type isn't shown. Enter: done. Ctrl-U: start again. Ctrl-C: stop.";
    size_t n = 0, p = strlen(prompt), h = sizeof help - 1;
    uint8_t draw[SOS_SCREEN_HEAD + 2 * SOS_SCREEN_ROW_HEAD + sizeof help + 80];
    p = p < 80 ? p : 80;
    const uint8_t head[SOS_SCREEN_HEAD] = { SOS_SCREEN_DRAW_END | SOS_SCREEN_DRAW_CURSOR, 0, 0, (uint8_t)p, 0 };
    const uint8_t first[] = { 0, 0, (uint8_t)p, 0 }, third[] = { 2, 0, (uint8_t)h, 0 };
    uint8_t *at = draw;
    memcpy(at, head, sizeof head), at += sizeof head;
    memcpy(at, first, sizeof first), at += sizeof first;
    memcpy(at, prompt, p), at += p;
    memcpy(at, third, sizeof third), at += sizeof third;
    memcpy(at, help, h), at += h;
    bool done = false, stopped = false, full = false;
    while (!done && !stopped) {
        r = sos(SOS_CALL_SCREEN_DRAW, (uintptr_t)draw, (uintptr_t)(at - draw), 0, 0);
        r = r < 0 ? r : sos(SOS_CALL_SCREEN_KEY, (uintptr_t)keys, sizeof keys, SOS_SCREEN_FOREVER, 0);
        stopped = r < 0;
        for (int i = 0; i < r && !done && !stopped; i++) {
            uint32_t k = keys[1 + i], c = k >= SOS_KEY_CHAR && k < SOS_KEY_RESIZE ? k - SOS_KEY_CHAR : k;
            done = k == '\r' || k == '\n';
            stopped = k == 3;
            if (k == 21)
                n = 0, full = false;
            if (k == 127 || k == 8)
                while (n && ((unsigned char)line[--n] & 0xc0) == 0x80) {}
            if (c < ' ' || c == 127 || (k >= 0x80 && k < SOS_KEY_CHAR) || k >= SOS_KEY_RESIZE)
                continue;
            char u[4];
            size_t m = 0;
            if (c < 0x80)
                u[m++] = (char)c;
            else {
                if (c >= 0x10000)
                    u[m++] = (char)(0xf0 | c >> 18), u[m++] = (char)(0x80 | (c >> 12 & 63));
                else if (c >= 0x800)
                    u[m++] = (char)(0xe0 | c >> 12);
                u[m++] = (char)(c >= 0x800 ? 0x80 | (c >> 6 & 63) : 0xc0 | c >> 6);
                u[m++] = (char)(0x80 | (c & 63));
            }
            full |= n + m >= room;
            if (!full)
                memcpy(line + n, u, m), n += m;
            wc_ForceZero(u, sizeof u);
        }
        wc_ForceZero(keys, sizeof keys);
    }
    line[n] = '\0';
    sos(SOS_CALL_SCREEN_CLOSE, 0, 0, 0, 0);
    if (full && !stopped)               // never a part of it, as if that were the whole
        *why = "the passphrase is too long";
    if (stopped || full)
        wc_ForceZero(line, room);
    return done && !full;
}

// A line as it is typed, or from a file. False: there is none.
static bool shown(const char *prompt, char *line, size_t room) {
    size_t n = 0;
    sos(SOS_CALL_WRITE, 2, (uintptr_t)prompt, strlen(prompt), 0);
    for (;;) {
        char c;
        int r = sos(SOS_CALL_READ, 0, (uintptr_t)&c, 1, 0);
        if (r <= 0 && !n)
            return false;
        if (r <= 0 || c == '\n' || n == room - 1)
            break;
        if (c != '\r')
            line[n++] = c;
    }
    line[n] = '\0';
    return true;
}

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn fn, void *arg) {
    char line[SHELL_LINE_MAX + 1];
    const char *why = NULL;
    host_flush();
    bool got = secret ? hidden(prompt, line, sizeof line, &why) : shown(prompt, line, sizeof line);
    if (why)
        say_all(sh, "pkg: ", why, NULL);
    fn(sh, got ? line : NULL, arg);
    wc_ForceZero(line, sizeof line);
}
