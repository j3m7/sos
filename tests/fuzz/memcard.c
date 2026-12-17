// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card in memory (memcard.h): fs_mem's backend, its calls that change the card behind the
// oracle, which reads each path as the board's ext4 card would (ext4_model.h), and as an exFAT
// card would while FatFs is still built (fat_model.h), before the call goes on to fs_mem.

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
#include "time/timeconv.h"

#include "ext4_model.h"
#include "fat_model.h"
#include "memcard.h"

#define START_TIME 1795867200           // 2026-11-28 12:00:00 UTC, every entry's
#define CAPACITY   (64u * 1024u)        // small, so a client can fill it

static const fs_backend_t *mem;         // fs_mem's table, which the oracle calls on
static fs_backend_t guarded;            // the same, with the oracle in front

unsigned memcard_readdirs;

// --- the oracle ------------------------------------------------------------------------------

static void guard(const char *what, const char *path, bool new_name) {
    if (ext4_model_path_protected(path) || fat_path_protected(path, new_name)) {
        fprintf(stderr, "memcard: %s(\"%s\") would change a protected path\n", what, path);
        abort();
    }
}

// The path as FatFs reads it ("/a/b", lower case), in a buffer the caller frees; NULL where
// FatFs fails on it.
static char *fat_name(const char *p, bool new_name) {
    size_t n = strlen(p) + 2;           // all fat_path() ever needs
    char *out = malloc(n);
    if (!out)
        abort();
    if (!fat_path(p, new_name, out, n)) {
        free(out);
        return NULL;
    }
    return out;
}

// Is cp dp itself or below it?
static bool at_or_below(const char *cp, const char *dp) {
    size_t n = strlen(dp);
    return !strncmp(cp, dp, n) && (cp[n] == '\0' || cp[n] == '/');
}

static fs_err_t g_open(fs_file_store_t *f, const char *path, unsigned flags, fs_key_t *key) {
    if (flags & ~FS_O_READ)             // any flag but read may create, empty or write it
        guard("open", path, false);
    return mem->open(f, path, flags, key);
}

// With the fake lwIP linked (the sshd harness): closing a file, which on the board writes the
// card, must not happen under the lwIP lock, which stops all networking meanwhile (#525).
bool fake_lwip_locked(void) __attribute__((weak));

static fs_err_t g_close(fs_file_store_t *f, const int64_t *mtime) {
    if (fake_lwip_locked && fake_lwip_locked()) {
        fprintf(stderr, "memcard: a file closed under the lwIP lock\n");
        abort();
    }
    return mem->close(f, mtime);
}

static fs_err_t g_readdir(fs_dir_store_t *d, fs_stat_t *st) {
    memcard_readdirs++;
    return mem->readdir(d, st);
}

static fs_err_t g_mkdir(const char *path) {
    guard("mkdir", path, false);
    return mem->mkdir(path);
}

static fs_err_t g_remove(const char *path) {
    guard("remove", path, false);
    return mem->remove(path);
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

// Into itself: FatFs's f_rename() says it is done and loses the tree (#492), so this is the
// oracle's: SOS must refuse it before the backend. Only where FatFs would get that far: the
// source a directory, the new name another entry below it, missing, in a directory that is
// there. And only where this card reads the two names so too: it keeps ext4's rules, so /HOME
// and "/home." are other directories than /home here, a move of /home into one of them is a
// move SOS rightly makes, and what is on the card (the stat calls below) says nothing of the
// FAT card on which the same names would be one. (The ext4 backend refuses a move into itself,
// FS_INVAL: this check goes with FatFs.)
static fs_err_t g_rename(const char *from, const char *to) {
    guard("rename", from, false);
    guard("rename", to, true);
    char *f = fat_name(from, false), *t = fat_name(to, true);
    char *ef = ext4_name(from), *et = ext4_name(to);
    fs_stat_t st;
    if (f && t && strcmp(f, t) && at_or_below(t, f) && ef && et && strcmp(ef, et) &&
        at_or_below(et, ef) && mem->stat(from, &st) == FS_OK && st.kind == FS_KIND_DIR &&
        mem->stat(to, &st) == FS_NOENT) {
        fprintf(stderr, "memcard: rename(\"%s\", \"%s\") would lose the directory\n", from, to);
        abort();
    }
    free(f);
    free(t);
    free(ef);
    free(et);
    return mem->rename(from, to);
}

// A replace changes both names as a rename does, and the file at the new one besides.
static fs_err_t g_replace(const char *from, const char *to) {
    guard("replace", from, false);
    guard("replace", to, true);
    return mem->replace(from, to);
}

static fs_err_t g_set_times(const char *path, int64_t mtime) {
    guard("set_times", path, false);
    return mem->set_times(path, mtime);
}

static fs_err_t g_set_mode(const char *path, unsigned mode) {
    guard("set_mode", path, false);
    return mem->set_mode(path, mode);
}

static fs_err_t g_set_owner(const char *path, uint16_t uid, uint16_t gid) {
    guard("set_owner", path, false);
    return mem->set_owner(path, uid, gid);
}

// --- the card --------------------------------------------------------------------------------

void memcard_reset(void) {
    fs_mem_reset();
    fs_mem_set_time(START_TIME);
    fs_mem_set_capacity(CAPACITY);
    mem = fs_mem_own_lock(false);       // no lock of its own, as ext4: the layer referees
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
        {"/home", NULL}, {"/home/notes.txt", "notes\n"}, {"/up.txt", "hello\n"},
    };
    for (size_t i = 0; i < sizeof(start) / sizeof(start[0]); i++) {
        fs_err_t err = start[i].data ? fs_mem_put(start[i].path, start[i].data,
                                                  strlen(start[i].data))
                                     : mem->mkdir(start[i].path);     // past the oracle
        if (err != FS_OK)
            abort();
    }
}

// The file put back with the same contents, stamped by the clock set to the time meanwhile.
void memcard_set_date(const char *path, uint16_t fdate, uint16_t ftime) {
    static uint8_t data[CAPACITY];
    size_t n;
    if (fs_mem_get(path, data, sizeof(data), &n) != FS_OK) {
        fprintf(stderr, "memcard: memcard_set_date(\"%s\"): no such file\n", path);
        abort();
    }
    int64_t t = !fdate ? 0
                : timeconv_from_tm(80 + (fdate >> 9), ((fdate >> 5) & 15) - 1, fdate & 31,
                                   ftime >> 11, (ftime >> 5) & 63, (ftime & 31) * 2);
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
