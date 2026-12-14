// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card in memory (memcard.h). Entries are kept by the path fat_path() gives ("/a/b",
// lower case); the root is always there and is no entry. Like FatFs with FF_FS_LOCK: a file
// open for writing is open once, and an open file can't be removed or renamed.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/sdcard.h"
#include "shell/shell.h"

#include "../fs_stub_backend.h"
#include "fat_model.h"
#include "memcard.h"

#define CARD_ENTRIES 32
#define CARD_PATH    256
#define CARD_FILE    8192
#define CARD_DIRS    8                  // directories open at once
#define DIR_STRIDE   (CARD_ENTRIES + 1)  // DIR.next: directory * DIR_STRIDE + next entry

typedef struct {
    bool used, dir;
    BYTE attr;
    bool dated;                         // memcard_set_date()'s fdate and ftime, not the default
    uint16_t fdate, ftime;
    char path[CARD_PATH];
    uint8_t data[CARD_FILE];
    size_t len;
    int readers, writers;
} entry_t;

static entry_t card[CARD_ENTRIES];
static struct {
    bool used;
    char path[CARD_PATH];
} dirs[CARD_DIRS];

// --- the oracle ------------------------------------------------------------------------------

static void guard(const char *what, const char *path, bool new_name) {
    if (fat_path_protected(path, new_name)) {
        fprintf(stderr, "memcard: %s(\"%s\") would change a protected path\n", what, path);
        abort();
    }
}

// --- paths and entries -----------------------------------------------------------------------

// The card path for p, or false (FR_INVALID_NAME) where FatFs fails on it.
static bool canon(const char *p, bool new_name, char out[CARD_PATH]) {
    return fat_path(p, new_name, out, CARD_PATH);
}

static int find(const char *cp) {
    for (int i = 0; i < CARD_ENTRIES; i++)
        if (card[i].used && !strcmp(card[i].path, cp))
            return i;
    return -1;
}

static bool is_root(const char *cp) {
    return !strcmp(cp, "/");
}

// Is cp's parent directory there?
static bool parent_there(const char *cp) {
    const char *slash = strrchr(cp, '/');
    if (slash == cp)
        return true;                    // in the root
    char parent[CARD_PATH];
    size_t n = (size_t)(slash - cp);
    memcpy(parent, cp, n);
    parent[n] = '\0';
    int i = find(parent);
    return i >= 0 && card[i].dir;
}

// Is cp directly in directory dp?
static bool in_dir(const char *cp, const char *dp) {
    const char *slash = strrchr(cp, '/');
    size_t n = (size_t)(slash - cp);
    if (is_root(dp))
        return n == 0;
    return n == strlen(dp) && !strncmp(cp, dp, n);
}

// Is cp dp itself or below it?
static bool at_or_below(const char *cp, const char *dp) {
    size_t n = strlen(dp);
    return !strncmp(cp, dp, n) && (cp[n] == '\0' || cp[n] == '/');
}

static int add(const char *cp, bool dir) {
    for (int i = 0; i < CARD_ENTRIES; i++) {
        if (!card[i].used) {
            memset(&card[i], 0, sizeof(card[i]));
            card[i].used = true;
            card[i].dir = dir;
            card[i].attr = dir ? AM_DIR : AM_ARC;
            snprintf(card[i].path, sizeof(card[i].path), "%s", cp);
            return i;
        }
    }
    return -1;                          // the card is full
}

static void fill_info(const entry_t *e, FILINFO *fno) {
    memset(fno, 0, sizeof(*fno));
    fno->fsize = e->dir ? 0 : e->len;
    fno->fattrib = e->attr;
    fno->fdate = e->dated ? e->fdate : (uint16_t)((46u << 9) | (11u << 5) | 28u);  // 2026-11-28
    fno->ftime = e->dated ? e->ftime : (uint16_t)(12u << 11);
    snprintf(fno->fname, sizeof(fno->fname), "%s", strrchr(e->path, '/') + 1);
}

void memcard_reset(void) {
    memset(card, 0, sizeof(card));
    fs_init(&fs_stub_backend);          // the helpers on the layer reach this card
    memset(dirs, 0, sizeof(dirs));
    static const struct { const char *path; const char *data; } start[] = {
        {"/sys", NULL}, {"/sys/log", NULL}, {"/sys/log/syslog", "boot\n"},
        {"/var", NULL}, {"/var/conf", NULL}, {"/var/conf/tls", NULL},
        {"/var/conf/tls/roots.pem", "-----BEGIN CERTIFICATE-----\n"},
        {"/var/mail", NULL}, {"/var/mail/work", NULL},
        {"/home", NULL}, {"/home/notes.txt", "notes\n"}, {"/up.txt", "hello\n"},
    };
    for (size_t i = 0; i < sizeof(start) / sizeof(start[0]); i++) {
        int e = add(start[i].path, !start[i].data);
        if (start[i].data) {
            card[e].len = strlen(start[i].data);
            memcpy(card[e].data, start[i].data, card[e].len);
        }
    }
}

void memcard_set_date(const char *path, uint16_t fdate, uint16_t ftime) {
    char cp[CARD_PATH];
    int i = canon(path, false, cp) ? find(cp) : -1;
    if (i < 0) {
        fprintf(stderr, "memcard: memcard_set_date(\"%s\"): no such entry\n", path);
        abort();
    }
    card[i].dated = true;
    card[i].fdate = fdate;
    card[i].ftime = ftime;
}

// --- files -----------------------------------------------------------------------------------

static entry_t *open_file(const FIL *fp) {
    if (!fp || fp->slot < 0 || fp->slot >= CARD_ENTRIES || !card[fp->slot].used ||
        card[fp->slot].dir)
        return NULL;
    return &card[fp->slot];
}

FSIZE_t test_f_size(const FIL *fp) {
    const entry_t *e = open_file(fp);
    return e ? e->len : 0;
}

FRESULT f_open(FIL *fp, const char *path, BYTE mode) {
    fp->slot = -1;
    bool writing = mode & (FA_WRITE | FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS);
    if (writing)
        guard("f_open", path, false);
    char cp[CARD_PATH];
    if (!canon(path, false, cp))
        return FR_INVALID_NAME;
    if (is_root(cp))
        return FR_INVALID_NAME;
    if (!parent_there(cp))
        return FR_NO_PATH;
    int i = find(cp);
    if (i >= 0 && card[i].dir)
        return FR_DENIED;
    if (i >= 0 && (mode & FA_CREATE_NEW))
        return FR_EXIST;
    if (i >= 0 && (card[i].writers || ((mode & FA_WRITE) && card[i].readers)))
        return FR_LOCKED;
    if (i >= 0 && (mode & FA_WRITE) && (card[i].attr & AM_RDO))
        return FR_DENIED;
    if (i < 0) {
        if (!(mode & (FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS)))
            return FR_NO_FILE;
        if ((i = add(cp, false)) < 0)
            return FR_DENIED;           // the directory (here: the card) is full
    } else if (mode & FA_CREATE_ALWAYS) {
        card[i].len = 0;
    }
    fp->slot = i;
    fp->mode = mode;
    fp->pos = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND ? card[i].len : 0;
    if (mode & FA_WRITE)
        card[i].writers++;
    else
        card[i].readers++;
    return FR_OK;
}

// With the fake lwIP linked (the sshd harness): closing a file, which on the board writes the
// card, must not happen under the lwIP lock, which stops all networking meanwhile (#525).
bool fake_lwip_locked(void) __attribute__((weak));

FRESULT f_close(FIL *fp) {
    if (fake_lwip_locked && fake_lwip_locked()) {
        fprintf(stderr, "memcard: f_close() under the lwIP lock\n");
        abort();
    }
    entry_t *e = open_file(fp);
    if (!e)
        return FR_INVALID_OBJECT;
    if (fp->mode & FA_WRITE)
        e->writers--;
    else
        e->readers--;
    fp->slot = -1;
    return FR_OK;
}

FRESULT f_lseek(FIL *fp, FSIZE_t ofs) {
    entry_t *e = open_file(fp);
    if (!e)
        return FR_INVALID_OBJECT;
    if (ofs > e->len && !(fp->mode & FA_WRITE))
        ofs = e->len;                   // FatFs clips a read-only seek to the end
    fp->pos = ofs;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    *br = 0;
    entry_t *e = open_file(fp);
    if (!e)
        return FR_INVALID_OBJECT;
    if (!(fp->mode & FA_READ))
        return FR_DENIED;
    if (fp->pos < e->len) {
        size_t n = e->len - (size_t)fp->pos;
        if (n > btr)
            n = btr;
        memcpy(buf, e->data + fp->pos, n);
        fp->pos += n;
        *br = (UINT)n;
    }
    return FR_OK;
}

FRESULT f_write(FIL *fp, const void *buf, UINT btw, UINT *bw) {
    *bw = 0;
    entry_t *e = open_file(fp);
    if (!e)
        return FR_INVALID_OBJECT;
    if (!(fp->mode & FA_WRITE))
        return FR_DENIED;
    if (fp->pos >= CARD_FILE)
        return FR_OK;                   // the card is full: nothing written, as FatFs
    size_t n = CARD_FILE - (size_t)fp->pos;
    if (n > btw)
        n = btw;
    if (fp->pos > e->len)
        memset(e->data + e->len, 0, (size_t)fp->pos - e->len);
    memcpy(e->data + fp->pos, buf, n);
    fp->pos += n;
    if (fp->pos > e->len)
        e->len = (size_t)fp->pos;
    *bw = (UINT)n;
    return FR_OK;
}

// SETSTAT's size (src/ssh/sftp_fs.c, #676): the file ends at the position. The open for writing
// was guarded.
FRESULT f_truncate(FIL *fp) {
    entry_t *e = open_file(fp);
    if (!e)
        return FR_INVALID_OBJECT;
    if (!(fp->mode & FA_WRITE))
        return FR_DENIED;
    if (fp->pos < e->len)
        e->len = (size_t)fp->pos;
    return FR_OK;
}

FRESULT f_sync(FIL *fp) {
    return open_file(fp) ? FR_OK : FR_INVALID_OBJECT;
}

// --- names -----------------------------------------------------------------------------------

FRESULT f_stat(const char *path, FILINFO *fno) {
    char cp[CARD_PATH];
    if (!canon(path, false, cp) || is_root(cp))
        return FR_INVALID_NAME;         // FatFs's f_stat on the root, too
    if (!parent_there(cp))
        return FR_NO_PATH;
    int i = find(cp);
    if (i < 0)
        return FR_NO_FILE;
    if (fno)
        fill_info(&card[i], fno);
    return FR_OK;
}

FRESULT f_opendir(DIR *dp, const char *path) {
    dp->next = -1;
    // f_opendir names the directory itself, so a last "." or ".." is fine ("/x/.." is /x on
    // exFAT): read the path of a name inside it, then drop that name.
    char inside[CARD_PATH + 3], cp[CARD_PATH];
    if ((size_t)snprintf(inside, sizeof(inside), "%s/_", path) >= sizeof(inside) ||
        !canon(inside, false, cp))
        return FR_INVALID_NAME;
    char *last = strrchr(cp, '/');
    if (last == cp)
        last[1] = '\0';                 // "/_": the root
    else
        *last = '\0';
    if (!is_root(cp)) {
        int i = find(cp);
        if (i < 0)
            return parent_there(cp) ? FR_NO_FILE : FR_NO_PATH;
        if (!card[i].dir)
            return FR_NO_PATH;
    }
    for (int d = 0; d < CARD_DIRS; d++) {
        if (!dirs[d].used) {
            dirs[d].used = true;
            snprintf(dirs[d].path, sizeof(dirs[d].path), "%s", cp);
            dp->next = d * DIR_STRIDE;
            return FR_OK;
        }
    }
    return FR_TOO_MANY_OPEN_FILES;
}

unsigned memcard_readdirs;

FRESULT f_readdir(DIR *dp, FILINFO *fno) {
    if (fno)
        memcard_readdirs++;
    int d = dp->next < 0 ? -1 : dp->next / DIR_STRIDE;
    if (d < 0 || d >= CARD_DIRS || !dirs[d].used)
        return FR_INVALID_OBJECT;
    if (!fno) {
        dp->next = d * DIR_STRIDE;      // FatFs: a NULL fno rewinds
        return FR_OK;
    }
    for (int i = dp->next % DIR_STRIDE; i < CARD_ENTRIES; i++) {
        if (card[i].used && in_dir(card[i].path, dirs[d].path)) {
            fill_info(&card[i], fno);
            dp->next = d * DIR_STRIDE + i + 1;
            return FR_OK;
        }
    }
    memset(fno, 0, sizeof(*fno));       // the end: an empty name
    return FR_OK;
}

FRESULT f_closedir(DIR *dp) {
    int d = dp->next < 0 ? -1 : dp->next / DIR_STRIDE;
    if (d < 0 || d >= CARD_DIRS || !dirs[d].used)
        return FR_INVALID_OBJECT;
    dirs[d].used = false;
    dp->next = -1;
    return FR_OK;
}

FRESULT f_mkdir(const char *path) {
    guard("f_mkdir", path, false);
    char cp[CARD_PATH];
    if (!canon(path, false, cp))
        return FR_INVALID_NAME;
    if (is_root(cp) || find(cp) >= 0)
        return FR_EXIST;
    if (!parent_there(cp))
        return FR_NO_PATH;
    return add(cp, true) < 0 ? FR_DENIED : FR_OK;
}

FRESULT f_unlink(const char *path) {
    guard("f_unlink", path, false);
    char cp[CARD_PATH];
    if (!canon(path, false, cp) || is_root(cp))
        return FR_INVALID_NAME;
    if (!parent_there(cp))
        return FR_NO_PATH;
    int i = find(cp);
    if (i < 0)
        return FR_NO_FILE;
    if (card[i].readers || card[i].writers)
        return FR_LOCKED;
    if (card[i].attr & AM_RDO)
        return FR_DENIED;
    if (card[i].dir) {
        for (int j = 0; j < CARD_ENTRIES; j++)
            if (card[j].used && in_dir(card[j].path, cp))
                return FR_DENIED;       // not empty
        for (int d = 0; d < CARD_DIRS; d++)
            if (dirs[d].used && !strcmp(dirs[d].path, cp))
                return FR_LOCKED;
    }
    card[i].used = false;
    return FR_OK;
}

FRESULT f_rename(const char *path_old, const char *path_new) {
    guard("f_rename", path_old, false);
    guard("f_rename", path_new, true);
    char from[CARD_PATH], to[CARD_PATH];
    if (!canon(path_old, false, from) || is_root(from) || !canon(path_new, true, to) ||
        is_root(to))
        return FR_INVALID_NAME;
    if (!parent_there(from))
        return FR_NO_PATH;
    int i = find(from);
    if (i < 0)
        return FR_NO_FILE;
    if (!parent_there(to))
        return FR_NO_PATH;
    int k = find(to);
    if (k == i)
        return FR_OK;                   // the same entry (another case): FatFs renames in place
    if (k >= 0)
        return FR_EXIST;
    // Into itself: FatFs returns FR_OK and loses the tree (#492), so this is the oracle's: SOS
    // must refuse it before f_rename().
    if (card[i].dir && at_or_below(to, from)) {
        fprintf(stderr, "memcard: f_rename(\"%s\", \"%s\") would lose the directory\n",
                path_old, path_new);
        abort();
    }
    size_t from_len = strlen(from);
    for (int j = 0; j < CARD_ENTRIES; j++)
        if (card[j].used && at_or_below(card[j].path, from) &&
            (card[j].readers || card[j].writers))
            return FR_LOCKED;
    for (int j = 0; j < CARD_ENTRIES; j++) {
        if (card[j].used && at_or_below(card[j].path, from)) {
            char moved[CARD_PATH];
            if ((size_t)snprintf(moved, sizeof(moved), "%s%s", to, card[j].path + from_len) >=
                sizeof(moved))
                return FR_INVALID_NAME;
            snprintf(card[j].path, sizeof(card[j].path), "%s", moved);
        }
    }
    return FR_OK;
}

FRESULT f_utime(const char *path, const FILINFO *fno) {
    (void)fno;
    guard("f_utime", path, false);
    char cp[CARD_PATH];
    if (!canon(path, false, cp) || is_root(cp))
        return FR_INVALID_NAME;
    return find(cp) >= 0 ? FR_OK : parent_there(cp) ? FR_NO_FILE : FR_NO_PATH;
}

FRESULT f_chmod(const char *path, BYTE attr, BYTE mask) {
    guard("f_chmod", path, false);
    char cp[CARD_PATH];
    if (!canon(path, false, cp) || is_root(cp))
        return FR_INVALID_NAME;
    int i = find(cp);
    if (i < 0)
        return parent_there(cp) ? FR_NO_FILE : FR_NO_PATH;
    mask &= AM_RDO | AM_HID | AM_SYS | AM_ARC;
    card[i].attr = (BYTE)((card[i].attr & ~mask) | (attr & mask));
    return FR_OK;
}

FRESULT f_getcwd(char *buff, UINT len) {
    if (len < 2)
        return FR_NOT_ENOUGH_CORE;
    strcpy(buff, "/");
    return FR_OK;
}

const char *FRESULT_str(FRESULT i) {
    (void)i;
    return "error";
}

// --- what files.c needs besides FatFs --------------------------------------------------------

#ifndef MEMCARD_NO_TIME                 // the sshd_tcp target's fake lwIP has a clock
uint64_t time_us_64(void) { return 0; }
#endif
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
bool shell_job_room(shell_t *sh, int need) { return shell_write_space(sh) >= need; }
void shell_job_wait_room(shell_t *sh, uint64_t until_us) { (void)sh; (void)until_us; }
uint64_t shell_now_us(void) { return 0; }
void shell_job_ready(shell_t *sh) { (void)sh; }  // the main loop's sleep (#1079): none here
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }
#include "../shell_pipe_stub.h"
