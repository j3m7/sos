// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card in memory (memcard.h): fs_mem's backend, its calls that change the card behind the
// oracle, which reads each path as the board's ext4 card would (ext4_model.h), before the call
// goes on to fs_mem.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/sdcard.h"
#include "fs/fs_backend.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"

#include "ext4_model.h"
#include "memcard.h"

#define START_TIME 1795867200           // 2026-11-28 12:00:00 UTC, every entry's
#define CAPACITY   (64u * 1024u)        // small, so a client can fill it

static const fs_backend_t *mem;         // fs_mem's table, which the oracle calls on
static fs_backend_t guarded;            // the same, with the oracle in front

unsigned memcard_readdirs;

// --- the oracle ------------------------------------------------------------------------------

// A change that was made to a protected path by someone who isn't root: the owners and modes of
// the layout (permissions.md §5) keep an ordinary credential out of /sys, /var and /var/conf, and
// this is the oracle that they do, whatever the layer and the backend do between them.
static fs_err_t guard(const char *what, const fs_cred_t *who, const char *path, fs_err_t err) {
    if (err == FS_OK && !fs_cred_is_root(who) && ext4_model_path_protected(path)) {
        fprintf(stderr, "memcard: %s(\"%s\") changed a protected path\n", what, path);
        abort();
    }
    return err;
}

// Is cp dp itself or below it?
static bool at_or_below(const char *cp, const char *dp) {
    size_t n = strlen(dp);
    return !strncmp(cp, dp, n) && (cp[n] == '\0' || cp[n] == '/');
}

static fs_err_t g_open(fs_file_store_t *f, const fs_cred_t *who, const char *path, unsigned flags,
                       fs_key_t *key) {
    fs_stat_t st;
    const bool makes = mem->stat(NULL, path, &st) != FS_OK;     // not there, as far as can be told
    fs_err_t err = mem->open(f, who, path, flags, key);
    // FS_O_CREATE and what goes with it do nothing to a file that is there; any other flag may empty or write it.
    if (makes || (flags & ~(FS_O_READ | FS_O_EXEC | FS_O_CREATE | FS_O_PRIVATE)))
        guard("open", who, path, err);
    return err;
}

// With the fake lwIP linked (the sshd harness): closing a file, which on the board writes the
// card, must not happen under the lwIP lock, which stops all networking meanwhile (#525).
bool fake_lwip_locked(void) __attribute__((weak));

static fs_err_t g_close(fs_file_store_t *f, const fs_time_t *mtime, unsigned mode) {
    if (fake_lwip_locked && fake_lwip_locked()) {
        fprintf(stderr, "memcard: a file closed under the lwIP lock\n");
        abort();
    }
    return mem->close(f, mtime, mode);
}

static fs_err_t g_readdir(fs_dir_store_t *d, fs_stat_t *st, bool names) {
    memcard_readdirs++;
    return mem->readdir(d, st, names);
}

static fs_err_t g_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    return guard("mkdir", who, path, mem->mkdir(who, path, flags));
}

static fs_err_t g_remove(const fs_cred_t *who, const char *path) {
    return guard("remove", who, path, mem->remove(who, path));
}

// The path as the ext4 card reads it (ext4_model.h), in a buffer the caller frees; NULL where
// nothing reaches the card.
static char *ext4_name(const char *p) {
    size_t n = strlen(p) + 2;           // all ext4_model_path() ever needs
    char *out = malloc(n);
    if (!out)
        abort();
    if (!ext4_model_path(p, out, n)) {
        free(out);
        return NULL;
    }
    return out;
}

// Into itself: a file system that doesn't check (FatFs's f_rename() didn't) says it is done and
// loses the tree (#492), so this is the oracle's: SOS must refuse it before the backend (the
// ext4 backend refuses it too, FS_INVAL). The source a directory, the new name another entry
// below it, missing, as ext4 reads the names (/HOME and "/home." are other directories than
// /home: a move of /home into one of them is a move SOS rightly makes).
static fs_err_t g_rename(const fs_cred_t *who, const char *from, const char *to) {
    char *ef = ext4_name(from), *et = ext4_name(to);
    fs_stat_t st;
    if (ef && et && strcmp(ef, et) && at_or_below(et, ef) && mem->stat(NULL, from, &st) == FS_OK &&
        st.kind == FS_KIND_DIR && mem->stat(NULL, to, &st) == FS_NOENT) {
        fprintf(stderr, "memcard: rename(\"%s\", \"%s\") would lose the directory\n", from, to);
        abort();
    }
    free(ef);
    free(et);
    fs_err_t err = mem->rename(who, from, to);
    guard("rename", who, from, err);
    return guard("rename", who, to, err);
}

// A replace changes both names as a rename does, and the file at the new one besides.
static fs_err_t g_replace(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err = mem->replace(who, from, to);
    guard("replace", who, from, err);
    return guard("replace", who, to, err);
}

static fs_err_t g_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime) {
    return guard("set_times", who, path, mem->set_times(who, path, mtime));
}

static fs_err_t g_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    return guard("set_mode", who, path, mem->set_mode(who, path, mode));
}

static fs_err_t g_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    return guard("set_owner", who, path, mem->set_owner(who, path, uid, gid));
}

// --- the card --------------------------------------------------------------------------------

void memcard_reset(void) {
    fs_mem_reset();
    fs_mem_set_time(START_TIME);
    fs_mem_set_capacity(CAPACITY);
    mem = &fs_mem_backend;
    guarded = *mem;
    guarded.open = g_open;
    guarded.close = g_close;
    guarded.readdir = g_readdir;
    guarded.mkdir = g_mkdir;
    guarded.remove = g_remove;
    guarded.rename = g_rename;
    guarded.replace = g_replace;
    guarded.set_times = g_set_times;
    guarded.set_mode = g_set_mode;
    guarded.set_owner = g_set_owner;
    fs_init(&guarded);
    // In this order, which is the order a listing gives them.
    static const struct { const char *path; const char *data; } start[] = {
        {"/sys", NULL}, {"/sys/log", NULL}, {"/sys/log/syslog", "boot\n"},
        {"/var", NULL}, {"/var/conf", NULL}, {"/var/conf/tls", NULL},
        {"/var/conf/tls/roots.pem", "-----BEGIN CERTIFICATE-----\n"},
        {"/var/mail", NULL}, {"/var/mail/work", NULL},
        {"/home", NULL}, {"/home/notes.txt", "notes\n"},
        {MEMCARD_HOME, NULL}, {MEMCARD_HOME "/up.txt", "mine\n"}, {"/up.txt", "hello\n"},
    };
    for (size_t i = 0; i < sizeof(start) / sizeof(start[0]); i++) {
        // A directory past the oracle, as the firmware's own (FS_SYSTEM).
        fs_err_t err = start[i].data ? fs_mem_put(start[i].path, start[i].data,
                                                  strlen(start[i].data))
                                     : mem->mkdir(&FS_SYSTEM, start[i].path, 0);
        if (err == FS_OK && !strncmp(start[i].path, MEMCARD_HOME, strlen(MEMCARD_HOME)))
            err = mem->set_owner(&FS_SYSTEM, start[i].path, FS_UID_NOBODY, FS_UID_NOBODY);
        if (err != FS_OK)
            abort();
    }
    // As the firmware's layout has it (files/stage.c). fs_mem's own top is 0777: anyone could rename /var.
    if (mem->set_mode(&FS_SYSTEM, "/", 0755) != FS_OK)
        abort();
}

// The file put back with the same contents, stamped by the clock set to the time meanwhile.
void memcard_set_mtime(const char *path, int64_t t) {
    static uint8_t data[CAPACITY];
    size_t n;
    if (fs_mem_get(path, data, sizeof(data), &n) != FS_OK) {
        fprintf(stderr, "memcard: memcard_set_mtime(\"%s\"): no such file\n", path);
        abort();
    }
    fs_mem_set_time(t);
    fs_err_t err = fs_mem_put(path, data, n);
    fs_mem_set_time(START_TIME);
    if (err != FS_OK)
        abort();
}

// --- what files.c needs besides the layer ---------------------------------------------------

#ifndef MEMCARD_NO_TIME                 // the sshd_tcp target's fake lwIP has a clock
uint64_t time_us_64(void) { return 0; }
#endif
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
bool shell_job_room(shell_t *sh, int need) { return shell_write_space(sh) >= need; }
void shell_job_wait_room(shell_t *sh, uint64_t until_us) { (void)sh; (void)until_us; }
uint64_t shell_now_us(void) { return 0; }
void shell_job_ready(shell_t *sh) { (void)sh; }  // the main loop's sleep (#1079): none here
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }
#include "../shell_pipe_stub.h"
