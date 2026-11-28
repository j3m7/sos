// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sftp_fs.c: the file functions wolfSSH's SFTP server calls with what a logged-in client
// sent: paths, open flags, handles, offsets and lengths. A key that may log in is not one that
// may change /certs or /var/log (files_write_allowed(): SSH sessions aren't admin), so those
// checks face the client.
//
// Input: a list of operations (open, pread, pwrite, close, remove, rename, mkdir, rmdir), each a
// byte and its arguments from the input, run against a card in memory behind FatFs's functions
// (tests/stubs/ff.h), with the real src/files/files.c and path.c behind sftp_fs.c. Checked:
//   - nothing that changes the card reaches FatFs with a protected path. The check here is
//     written apart from src/files/path.c, from how FatFs itself reads a path (ff.c
//     get_ldnumber, follow_path, create_name, with SOS's ffconf.h: 4 volumes, relative paths,
//     long names): a drive prefix, '\' as '/', the end at a control character, "." and "..",
//     trailing spaces and dots dropped, ASCII case folded;
//   - every buffer stays in bounds (each is allocated at its exact size) and results are in
//     range: a handle 0..7 or -1, no more bytes than asked for;
//   - every handle the input leaves open closes, and then nothing holds the card (files_busy()).

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"

#include "fuzz.h"

// --- how FatFs reads a path -----------------------------------------------------------------------

#define MAX_DEPTH 32
#define NAME_MAX_ 64

typedef struct {
    unsigned n;
    char name[MAX_DEPTH][NAME_MAX_];      // lower case, trailing spaces and dots dropped
} fat_path_t;

static bool sep(char c) {
    return c == '/' || c == '\\';
}

// The volume-0 path FatFs would act on, or false where it would fail (another or no such
// volume, an invalid name, too deep or long for this check: the card stand-in then refuses).
static bool fat_path(const char *p, fat_path_t *out) {
    out->n = 0;
    // get_ldnumber(): a ':' before the end (a character < ' ') ends a drive number.
    const char *t = p;
    while ((unsigned char)*t >= ' ' && *t != ':')
        t++;
    if (*t == ':') {
        if (t - p != 1 || p[0] < '0' || p[0] > '3')
            return false;                 // FR_INVALID_DRIVE
        if (p[0] != '0')
            return false;                 // another volume: not the card
        p = t + 1;
    }
    // follow_path(): the current directory is the root (SOS never calls f_chdir).
    for (;;) {
        while (sep(*p))
            p++;
        if ((unsigned char)*p < ' ')
            return true;
        char name[NAME_MAX_ * 4];
        size_t n = 0;
        while ((unsigned char)*p >= ' ' && !sep(*p)) {
            if (strchr("*:<>|\"?\x7f", *p))
                return false;             // FR_INVALID_NAME
            if (n + 1 >= sizeof(name))
                return false;
            name[n++] = *p++;
        }
        if ((n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.')) {
            if (n == 2 && out->n)
                out->n--;                 // ".." at the root stays at the root
            continue;
        }
        while (n && (name[n - 1] == ' ' || name[n - 1] == '.'))
            n--;
        if (!n || n >= NAME_MAX_ || out->n >= MAX_DEPTH)
            return false;
        for (size_t i = 0; i < n; i++)
            out->name[out->n][i] = (name[i] >= 'A' && name[i] <= 'Z') ? (char)(name[i] + 32) : name[i];
        out->name[out->n][n] = '\0';
        out->n++;
    }
}

// /certs and below, /var/log and below, and /var itself.
static void check_unprotected(const char *path) {
    fat_path_t fp;
    if (!fat_path(path, &fp) || !fp.n)
        return;
    if (!strcmp(fp.name[0], "certs") ||
        (!strcmp(fp.name[0], "var") && (fp.n == 1 || !strcmp(fp.name[1], "log"))))
        abort();                          // a client changed a protected path
}

static bool fat_same(const fat_path_t *a, const fat_path_t *b) {
    if (a->n != b->n)
        return false;
    for (unsigned i = 0; i < a->n; i++)
        if (strcmp(a->name[i], b->name[i]))
            return false;
    return true;
}

// --- a card in memory, behind FatFs's functions ------------------------------------------------

#define CARD_FILES 6
#define FILE_MAX   512

static struct {
    bool used;
    fat_path_t path;
    uint8_t data[FILE_MAX];
    size_t len;
} card[CARD_FILES];

static FRESULT fail_with;               // what the next write or sync returns
static uint64_t now;

uint64_t time_us_64(void) {
    return now;
}

static int card_find(const fat_path_t *p) {
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].used && fat_same(&card[i].path, p))
            return i;
    return -1;
}

FSIZE_t test_f_size(const FIL *fp) {
    return card[fp->slot].len;
}

FRESULT f_open(FIL *fp, const char *path, BYTE mode) {
    if (mode & (FA_WRITE | FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS))
        check_unprotected(path);
    fat_path_t p;
    if (!fat_path(path, &p) || !p.n)
        return FR_INVALID_NAME;
    int i = card_find(&p);
    if (i < 0) {
        if (!(mode & (FA_CREATE_ALWAYS | FA_OPEN_ALWAYS | FA_CREATE_NEW)))
            return FR_NO_FILE;
        for (i = 0; i < CARD_FILES && card[i].used; i++)
            ;
        if (i == CARD_FILES)
            return FR_DENIED;
        card[i].used = true;
        card[i].path = p;
        card[i].len = 0;
    } else if ((mode & FA_OPEN_APPEND) != FA_OPEN_APPEND && (mode & FA_CREATE_ALWAYS)) {
        card[i].len = 0;
    }
    fp->slot = i;
    fp->mode = mode;
    fp->pos = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND ? card[i].len : 0;
    return FR_OK;
}

FRESULT f_close(FIL *fp) {
    (void)fp;
    return FR_OK;
}

FRESULT f_lseek(FIL *fp, FSIZE_t ofs) {
    if (ofs > FILE_MAX)
        return FR_DENIED;               // "the card is full"
    fp->pos = ofs;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    if (!(fp->mode & FA_READ))
        return FR_DENIED;
    size_t len = card[fp->slot].len;
    size_t left = len > fp->pos ? len - (size_t)fp->pos : 0;
    *br = btr < left ? btr : (UINT)left;
    memcpy(buf, card[fp->slot].data + fp->pos, *br);
    fp->pos += *br;
    return FR_OK;
}

FRESULT f_write(FIL *fp, const void *buf, UINT btw, UINT *bw) {
    if (!(fp->mode & FA_WRITE))
        return FR_DENIED;
    if (fail_with != FR_OK)
        return fail_with;
    size_t room = fp->pos < FILE_MAX ? FILE_MAX - (size_t)fp->pos : 0;
    *bw = btw < room ? btw : (UINT)room;
    memcpy(card[fp->slot].data + fp->pos, buf, *bw);
    fp->pos += *bw;
    if (fp->pos > card[fp->slot].len)
        card[fp->slot].len = (size_t)fp->pos;
    return FR_OK;
}

FRESULT f_sync(FIL *fp) {
    (void)fp;
    return fail_with;
}

FRESULT f_unlink(const char *path) {
    check_unprotected(path);
    fat_path_t p;
    if (!fat_path(path, &p))
        return FR_INVALID_NAME;
    int i = card_find(&p);
    if (i < 0)
        return FR_NO_FILE;
    card[i].used = false;               // (an open handle keeps its slot number: harmless here)
    return FR_OK;
}

FRESULT f_rename(const char *path_old, const char *path_new) {
    check_unprotected(path_old);
    check_unprotected(path_new);
    fat_path_t from, to;
    if (!fat_path(path_old, &from) || !fat_path(path_new, &to) || !to.n)
        return FR_INVALID_NAME;
    int i = card_find(&from);
    if (i < 0)
        return FR_NO_FILE;
    if (card_find(&to) >= 0)
        return FR_EXIST;
    card[i].path = to;
    return FR_OK;
}

FRESULT f_mkdir(const char *path) {
    check_unprotected(path);
    return FR_DENIED;                   // (directories aren't modelled)
}

// What files.c uses besides; SFTP never gets there.
FRESULT f_stat(const char *path, FILINFO *fno) { (void)path; (void)fno; return FR_NO_FILE; }
FRESULT f_opendir(DIR *dp, const char *path) { (void)dp; (void)path; return FR_NO_PATH; }
FRESULT f_readdir(DIR *dp, FILINFO *fno) { (void)dp; fno->fname[0] = '\0'; return FR_OK; }
FRESULT f_closedir(DIR *dp) { (void)dp; return FR_OK; }
const char *FRESULT_str(FRESULT i) { (void)i; return "error"; }
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }

// --- the operations -------------------------------------------------------------------------------

// A path from the input: a length byte, then that many bytes, in a buffer of exactly that size
// plus the NUL (so reading past the end is ASan's to see). The caller frees it.
static char *take_path(const uint8_t **data, size_t *size) {
    size_t n = fuzz_byte(data, size) % 96;
    if (n > *size)
        n = *size;
    char *p = malloc(n + 1);
    if (!p)
        abort();
    memcpy(p, *data, n);
    p[n] = '\0';                        // a NUL inside the input ends it earlier, as on the wire
    *data += n;
    *size -= n;
    return p;
}

static uint32_t take_u32(const uint8_t **data, size_t *size) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
        v = v << 8 | fuzz_byte(data, size);
    return v;
}

// An offset: small most of the time (so reads and writes land in the file), any 64 bits else.
static void take_offset(const uint8_t **data, size_t *size, unsigned int ofst[2]) {
    uint8_t how = fuzz_byte(data, size);
    if (how & 0x80) {
        ofst[0] = take_u32(data, size);
        ofst[1] = take_u32(data, size);
    } else {
        ofst[0] = how * 5u;
        ofst[1] = 0;
    }
}

// A length: 0..255 most of the time, sometimes negative or large.
static int take_len(const uint8_t **data, size_t *size) {
    uint8_t how = fuzz_byte(data, size);
    uint8_t n = fuzz_byte(data, size);
    switch (how & 3) {
    case 0:  return -(int)n - 1;
    case 1:  return n * 8;
    default: return n;
    }
}

static int take_fd(const uint8_t **data, size_t *size) {
    return (int)(fuzz_byte(data, size) % 12) - 2;      // -2 .. 9: a few outside 0..7
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    memset(card, 0, sizeof(card));
    fail_with = FR_OK;
    now = 1000000;
    bool opened[8] = {false};
    for (unsigned ops = 0; size && ops < 64; ops++) {
        uint8_t op = fuzz_byte(&data, &size);
        now += (uint64_t)(op >> 4) * 150000;           // up to 2.25 s between operations
        fail_with = (op & 0x08) && (op >> 7) ? FR_DISK_ERR : FR_OK;
        switch (op & 7) {
        case 0: {
            int flags = fuzz_byte(&data, &size) | (fuzz_byte(&data, &size) & 0x80) << 1;
            char *p = take_path(&data, &size);
            int fd = sftp_fs_open(p, flags);
            free(p);
            if (fd < -1 || fd > 7 || (fd >= 0 && opened[fd]))
                abort();
            if (fd >= 0)
                opened[fd] = true;
            break;
        }
        case 1:
        case 2: {
            int fd = take_fd(&data, &size), len = take_len(&data, &size);
            unsigned int ofst[2];
            take_offset(&data, &size, ofst);
            unsigned char *buf = malloc(len > 0 ? (size_t)len : 1);
            if (!buf)
                abort();
            int n;
            if ((op & 7) == 1) {
                n = sftp_fs_pread(fd, buf, len, ofst);
            } else {
                size_t have = len > 0 ? (size_t)len : 0;
                for (size_t i = 0; i < have; i++)
                    buf[i] = fuzz_byte(&data, &size);
                n = sftp_fs_pwrite(fd, buf, len, ofst);
            }
            free(buf);
            if (n < -1 || n > (len > 0 ? len : 0) || (n >= 0 && (fd < 0 || fd > 7 || !opened[fd])))
                abort();
            break;
        }
        case 3: {
            int fd = take_fd(&data, &size);
            int r = sftp_fs_close(fd);
            if (r != -1 && r != 0)
                abort();
            if (fd >= 0 && fd <= 7 && opened[fd])
                opened[fd] = false;
            else if (r == 0)
                abort();                                // closed what wasn't open
            break;
        }
        case 4:
        case 6:
        case 7: {
            char *p = take_path(&data, &size);
            int r = (op & 7) == 4 ? sftp_fs_remove(p) : (op & 7) == 6 ? sftp_fs_mkdir(p) : sftp_fs_rmdir(p);
            free(p);
            (void)r;
            break;
        }
        case 5: {
            char *from = take_path(&data, &size), *to = take_path(&data, &size);
            int r = sftp_fs_rename(from, to);
            free(from);
            free(to);
            (void)r;
            break;
        }
        }
    }
    fail_with = FR_OK;
    for (int fd = 0; fd < 8; fd++)
        if (opened[fd] && sftp_fs_close(fd) != 0)
            abort();
    if (files_busy())
        abort();                                        // a hold without its release
    return 0;
}
