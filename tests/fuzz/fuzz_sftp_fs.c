// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sftp_fs.c: the file functions wolfSSH's SFTP server calls with what a logged-in client
// sent: paths, open flags, handles, offsets and lengths. A key that may log in is not one that
// may change /sys or /var/conf (files_write_allowed(): SSH sessions aren't admin), so those
// checks face the client.
//
// Input: a list of operations (open, pread, pwrite, close, remove, rename, rmdir, and under one
// op byte mkdir and SETSTAT/FSETSTAT's: setstat_check, settime, truncate by path; ftruncate,
// fsettime, fsetstat_check by handle, #676), each a byte and its arguments from the input, run against a card in memory behind FatFs's functions
// (tests/stubs/ff.h), with the real src/files/files.c and path.c behind sftp_fs.c. Checked:
//   - nothing that changes the card reaches FatFs with a protected path on the exFAT card. The
//     check (tests/fuzz/fat_model.h) is written apart from src/files/path.c,
//     from how FatFs itself reads a path: a drive prefix, '\' as '/', the end at a control
//     character, "." and ".." (no dot entries on exFAT), trailing spaces and dots
//     dropped, ASCII case folded. Paths arrive as wolfSSH passes them on (take_path());
//   - every buffer stays in bounds (each is allocated at its exact size) and results are in
//     range: a handle 0..7 or -1, no more bytes than asked for;
//   - every handle the input leaves open closes, and then nothing holds the card (files_busy()).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"

#include "../fs_stub_backend.h"
#include "fat_model.h"
#include "fuzz.h"

// --- how FatFs reads a path (fat_model.h) --------------------------------------------------------

// Nothing that changes the card may reach FatFs with a protected path.
static void check_unprotected(const char *path, bool new_name) {
    if (fat_path_protected(path, new_name))
        abort();                          // a client changed a protected path
}

// What the card stand-in files a path under: as FatFs reads it on the board's exFAT card.
#define CARD_PATH 256

static bool card_path(const char *path, bool new_name, char out[CARD_PATH]) {
    return fat_path(path, new_name, out, CARD_PATH) && strcmp(out, "/");
}

// --- a card in memory, behind FatFs's functions ------------------------------------------------

#define CARD_FILES 6
#define FILE_MAX   512

static struct {
    bool used;
    char path[CARD_PATH];
    uint8_t data[FILE_MAX];
    size_t len;
} card[CARD_FILES];

static FRESULT fail_with;               // what the next write or sync returns
static uint64_t now;

uint64_t time_us_64(void) {
    return now;
}

static int card_find(const char *p) {
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].used && !strcmp(card[i].path, p))
            return i;
    return -1;
}

FSIZE_t test_f_size(const FIL *fp) {
    return card[fp->slot].len;
}

FRESULT f_open(FIL *fp, const char *path, BYTE mode) {
    if (mode & (FA_WRITE | FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS))
        check_unprotected(path, false);
    char p[CARD_PATH];
    if (!card_path(path, false, p))
        return FR_INVALID_NAME;
    int i = card_find(p);
    if (i < 0) {
        if (!(mode & (FA_CREATE_ALWAYS | FA_OPEN_ALWAYS | FA_CREATE_NEW)))
            return FR_NO_FILE;
        for (i = 0; i < CARD_FILES && card[i].used; i++)
            ;
        if (i == CARD_FILES)
            return FR_DENIED;
        card[i].used = true;
        strcpy(card[i].path, p);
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

FRESULT f_truncate(FIL *fp) {
    if (!(fp->mode & FA_WRITE))
        return FR_DENIED;
    if (fp->pos < card[fp->slot].len)
        card[fp->slot].len = (size_t)fp->pos;
    return FR_OK;
}

FRESULT f_utime(const char *path, const FILINFO *fno) {
    (void)fno;
    check_unprotected(path, false);
    char p[CARD_PATH];
    if (!card_path(path, false, p))
        return FR_INVALID_NAME;
    return card_find(p) >= 0 ? FR_OK : FR_NO_FILE;
}

FRESULT f_unlink(const char *path) {
    check_unprotected(path, false);
    char p[CARD_PATH];
    if (!card_path(path, false, p))
        return FR_INVALID_NAME;
    int i = card_find(p);
    if (i < 0)
        return FR_NO_FILE;
    card[i].used = false;               // (an open handle keeps its slot number: harmless here)
    return FR_OK;
}

FRESULT f_rename(const char *path_old, const char *path_new) {
    check_unprotected(path_old, false);
    check_unprotected(path_new, true);
    char from[CARD_PATH], to[CARD_PATH];
    if (!card_path(path_old, false, from) || !card_path(path_new, true, to))
        return FR_INVALID_NAME;
    int i = card_find(from);
    if (i < 0)
        return FR_NO_FILE;
    if (card_find(to) >= 0)
        return FR_EXIST;
    strcpy(card[i].path, to);
    return FR_OK;
}

FRESULT f_mkdir(const char *path) {
    check_unprotected(path, false);
    return FR_DENIED;                   // (directories aren't modelled)
}

// The card's files (SETSTAT's functions need the path to exist; sftp_fs_rename()'s
// samepath_move() sees them too). Directories aren't modelled.
FRESULT f_stat(const char *path, FILINFO *fno) {
    char p[CARD_PATH];
    if (!card_path(path, false, p))
        return FR_INVALID_NAME;
    int i = card_find(p);
    if (i < 0)
        return FR_NO_FILE;
    memset(fno, 0, sizeof(*fno));
    fno->fsize = card[i].len;
    const char *name = strrchr(p, '/');
    snprintf(fno->fname, sizeof(fno->fname), "%s", name ? name + 1 : p);
    return FR_OK;
}
FRESULT f_opendir(DIR *dp, const char *path) { (void)dp; (void)path; return FR_NO_PATH; }
FRESULT f_readdir(DIR *dp, FILINFO *fno) { (void)dp; fno->fname[0] = '\0'; return FR_OK; }
FRESULT f_closedir(DIR *dp) { (void)dp; return FR_OK; }
const char *FRESULT_str(FRESULT i) { (void)i; return "error"; }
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

// --- the operations -------------------------------------------------------------------------------

// What wolfSSH hands sftp_fs.c for a path a client sent: wolfsftp.c's GetAndCleanPath() puts
// every path through wolfSSH_RealPath() (ssh.c) first, with the default path "/" (pico-sshd's
// server.c). It splits on '/' and '\\', drops empty names and ".", takes ".." up (never above
// "/") and joins what's left with '/'; a path that doesn't fit its buffer is refused. So no "."
// or ".." name reaches sftp_fs.c (a raw "/var/log/../x" would mean /var/log/x on exFAT; that's
// for the shell's paths, fuzz_path.c). Returns false where wolfSSH refuses the request.
#define WOLFSSH_PATH 256                // GetAndCleanPath()'s buffers: WOLFSSH_MAX_FILENAME

static bool wolfssh_realpath(const char *in, char *out, size_t n) {
    size_t len = 1;
    out[0] = '/';
    out[1] = '\0';
    while (*in) {
        while (fat_sep(*in))
            in++;
        const char *seg = in;
        while (*in && !fat_sep(*in))
            in++;
        size_t slen = (size_t)(in - seg);
        if (slen == 0 || (slen == 1 && seg[0] == '.'))
            continue;
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            char *prev = strrchr(out, '/');
            if (prev == out)
                prev++;                 // keep the root's '/'
            *prev = '\0';
            len = (size_t)(prev - out);
            continue;
        }
        size_t sepn = len != 1 ? 1 : 0;
        if (slen >= n || len + sepn >= n - slen)
            return false;               // WS_INVALID_PATH_E
        if (sepn)
            out[len++] = '/';
        memcpy(out + len, seg, slen);
        len += slen;
        out[len] = '\0';
    }
    return true;
}

#include "../shell_pipe_stub.h"

// A path from the input: a length byte, then that many bytes (a NUL inside ends it earlier, as
// on the wire), then as wolfSSH passes it on, in a buffer of exactly its size plus the NUL (so
// reading past the end is ASan's to see). NULL where wolfSSH would refuse it; the caller frees
// it.
static char *take_path(const uint8_t **data, size_t *size) {
    size_t n = fuzz_byte(data, size) % 96;
    if (n > *size)
        n = *size;
    char raw[96], clean[WOLFSSH_PATH];
    memcpy(raw, *data, n);
    raw[n] = '\0';
    *data += n;
    *size -= n;
    if (!wolfssh_realpath(raw, clean, sizeof(clean)))
        return NULL;
    size_t len = strlen(clean);
    char *p = malloc(len + 1);
    if (!p)
        abort();
    memcpy(p, clean, len + 1);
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
    fs_init(&fs_stub_backend);          // the helpers on the layer reach this card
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
            int fd = p ? sftp_fs_open(p, flags) : -1;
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
        case 7: {
            char *p = take_path(&data, &size);
            if (p) {
                int r = (op & 7) == 4 ? sftp_fs_remove(p) : sftp_fs_rmdir(p);
                (void)r;
            }
            free(p);
            break;
        }
        case 6: {                                       // mkdir, and SETSTAT's (#676)
            uint8_t sub = fuzz_byte(&data, &size) % 7;
            int r;
            if (sub < 4) {
                char *p = take_path(&data, &size);
                uint32_t v = sub >= 2 ? take_u32(&data, &size) : 0;
                r = !p              ? -1
                    : sub == 0      ? sftp_fs_mkdir(p)
                    : sub == 1      ? sftp_fs_setstat_check(p)
                    : sub == 2      ? sftp_fs_settime(p, v)
                                    : sftp_fs_truncate(p, v);
                free(p);
                if (sub && r != 0 && r != -1)
                    abort();
            } else {
                int fd = take_fd(&data, &size);
                uint32_t v = sub < 6 ? take_u32(&data, &size) : 0;
                r = sub == 4 ? sftp_fs_ftruncate(fd, v)
                    : sub == 5 ? sftp_fs_fsettime(fd, v)
                               : sftp_fs_fsetstat_check(fd);
                if ((r != 0 && r != -1) || (r == 0 && (fd < 0 || fd > 7 || !opened[fd])))
                    abort();
            }
            break;
        }
        case 5: {
            char *from = take_path(&data, &size), *to = take_path(&data, &size);
            int r = from && to ? sftp_fs_rename(from, to) : -1;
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
