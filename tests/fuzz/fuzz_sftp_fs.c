// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sftp_fs.c: the file functions wolfSSH's SFTP server calls with what a logged-in client
// sent: paths, open flags, handles, offsets and lengths. A key that may log in is not one that
// may change /sys or /var/conf (the layer's test of owner and mode), so those
// checks face the client.
//
// Input: a list of operations (open, pread, pwrite, close, remove, rename, rmdir, and under one
// op byte mkdir and SETSTAT/FSETSTAT's: setstat_check, settime, truncate by path; ftruncate,
// fsettime, fsetstat_check by handle, #676), each a byte and its arguments from the input, run
// against the file layer's backend in memory (src/fs/fs_mem.c, an ext4 card as SOS's ext4
// backend shows it; a small one, so a client can fill it), with the real
// src/files/files.c and path.c behind sftp_fs.c. An op byte may make the card fail its next write
// and its next sync (fs_mem_fail()). Checked:
//   - nothing that changes the card reaches the backend with a protected path, as either
//     card reads it, a check written apart from src/files/path.c (tests/fuzz/ext4_model.h, from
//     the layer's check and the ext4 backend's walk): '/' alone separating, "." staying, ".."
//     going up, names by their bytes. Paths arrive as wolfSSH passes them on (take_path());
//   - every buffer stays in bounds (each is allocated at its exact size) and results are in
//     range: a handle 0..7 or -1, no more bytes than asked for;
//   - every handle the input leaves open closes, and then nothing holds the card (files_busy()).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs_backend.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"

#include <wolfssh/error.h>         // WS_PERMISSIONS: a refusal, as sftp_fs.c answers it
#include "ssh/sftp_fs.h"

#include "ext4_model.h"
#include "fuzz.h"

#define CAPACITY 4096u                  // the card's bytes for files

// --- the card: fs_mem, its calls that change it checked first ---------------------------------

// Nothing that changes the card may succeed on a protected path for an ordinary credential, as the
// ext4 card reads it: the layout's owners and modes keep it out (permissions.md §5).
static fs_err_t check_unprotected(const fs_cred_t *who, const char *path, fs_err_t err) {
    if (err == FS_OK && !fs_cred_is_root(who) && ext4_model_path_protected(path))
        abort();                          // a client changed a protected path
    return err;
}

static const fs_backend_t *mem;         // fs_mem's table
static fs_backend_t checked;            // the same, with the checks in front

static fs_err_t c_open(fs_file_store_t *f, const fs_cred_t *who, const char *path, unsigned flags,
                       fs_key_t *key) {
    fs_err_t err = mem->open(f, who, path, flags, key);
    if (flags & ~(FS_O_READ | FS_O_EXEC))   // any other flag may create, empty or write it
        check_unprotected(who, path, err);
    return err;
}

static fs_err_t c_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    return check_unprotected(who, path, mem->mkdir(who, path, flags));
}

static fs_err_t c_remove(const fs_cred_t *who, const char *path) {
    return check_unprotected(who, path, mem->remove(who, path));
}

static fs_err_t c_rename(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err = mem->rename(who, from, to);
    if (!strcmp(from, to))              // onto itself: nothing moves, whatever the name
        return err;
    check_unprotected(who, from, err);
    return check_unprotected(who, to, err);
}

static fs_err_t c_replace(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err = mem->replace(who, from, to);
    if (!strcmp(from, to))              // onto itself: nothing moves, whatever the name
        return err;
    check_unprotected(who, from, err);
    return check_unprotected(who, to, err);
}

static fs_err_t c_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime) {
    return check_unprotected(who, path, mem->set_times(who, path, mtime));
}

static fs_err_t c_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    return check_unprotected(who, path, mem->set_mode(who, path, mode));
}

static fs_err_t c_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid) {
    return check_unprotected(who, path, mem->set_owner(who, path, uid, gid));
}

static void card_reset(void) {
    fs_mem_reset();
    fs_mem_set_capacity(CAPACITY);
    mem = &fs_mem_backend;
    checked = *mem;
    checked.open = c_open;
    checked.mkdir = c_mkdir;
    checked.remove = c_remove;
    checked.rename = c_rename;
    checked.replace = c_replace;
    checked.set_times = c_set_times;
    checked.set_mode = c_set_mode;
    checked.set_owner = c_set_owner;
    fs_init(&checked);
    // The layout a mount leaves (permissions.md §5): the top and the protected directories are
    // root's at 0755, so what keeps a client out of them is the owner and the mode; /pub is a
    // directory anyone may write, for the successes.
    (void)fs_set_mode(&FS_SYSTEM, "/", 0755);
    (void)fs_mkdir(&FS_SYSTEM, "/sys");
    (void)fs_mkdir(&FS_SYSTEM, "/var");
    (void)fs_mkdir(&FS_SYSTEM, "/var/conf");
    (void)fs_mkdir(&FS_SYSTEM, "/pub");
    (void)fs_set_mode(&FS_SYSTEM, "/pub", 0777);
}

// The next write and the next sync fail with FS_IO, or neither. sftp_fs.c stops
// at the first failure, so this is every write and sync of the operation.
static void card_fail(bool fail) {
    fs_mem_fail(FS_MEM_WRITE, fail ? 1 : 0, FS_IO);
    fs_mem_fail(FS_MEM_SYNC, fail ? 1 : 0, FS_IO);
}

// --- what files.c needs besides the layer ----------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now;
}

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

// --- the operations -------------------------------------------------------------------------------

// What wolfSSH hands sftp_fs.c for a path a client sent: wolfsftp.c's GetAndCleanPath() puts
// every path through wolfSSH_RealPath() (ssh.c) first, with the default path "/" (pico-sshd's
// server.c). It splits on '/' and '\\', drops empty names and ".", takes ".." up (never above
// "/") and joins what's left with '/'; a path that doesn't fit its buffer is refused. So no "."
// or ".." name reaches sftp_fs.c (a raw "/var/log/../x" read as staying, as exFAT did, is
// for the shell's paths, fuzz_path.c). Returns false where wolfSSH refuses the request.
#define WOLFSSH_PATH 512                // GetAndCleanPath()'s buffers: WOLFSSH_MAX_FILENAME, as
                                        // src/ssh/sftp_wolf.c sets it (#1427)

// wolfSSH's own separators (port.h, WOLFSSH_SFTP_DELIM): it splits a client's path on '\\' too,
// so no '\\' reaches sftp_fs.c from a client.
static bool wolfssh_sep(char c) {
    return c == '/' || c == '\\';
}

static bool wolfssh_realpath(const char *in, char *out, size_t n) {
    size_t len = 1;
    out[0] = '/';
    out[1] = '\0';
    while (*in) {
        while (wolfssh_sep(*in))
            in++;
        const char *seg = in;
        while (*in && !wolfssh_sep(*in))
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
// reading past the end is ASan's to see). A RUN_BYTE among them stands for RUN_LEN bytes 'a', so
// that a short input holds a path at the file layer's limit, 511 bytes, and paths past it. NULL
// where wolfSSH would refuse it (GetAndCleanPath() takes a path of up to WOLFSSH_PATH - 1 bytes
// as it was sent, and as many once cleaned); the caller frees it.
#define RUN_BYTE 0x1f
#define RUN_LEN  50

static char *take_path(const uint8_t **data, size_t *size) {
    size_t n = fuzz_byte(data, size) % 96;
    if (n > *size)
        n = *size;
    char raw[96 * RUN_LEN], clean[WOLFSSH_PATH];
    size_t rlen = 0;
    for (size_t i = 0; i < n; i++) {
        if ((*data)[i] == RUN_BYTE) {
            memset(raw + rlen, 'a', RUN_LEN);
            rlen += RUN_LEN;
        } else {
            raw[rlen++] = (char)(*data)[i];
        }
    }
    raw[rlen] = '\0';
    *data += n;
    *size -= n;
    if (strlen(raw) >= WOLFSSH_PATH || !wolfssh_realpath(raw, clean, sizeof(clean)))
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

// A call's failure: -1, or WS_PERMISSIONS for a refusal by owner and mode (sftp_fs.c).
static bool failed(int r) {
    return r == -1 || r == WS_PERMISSIONS;
}

static int take_fd(const uint8_t **data, size_t *size) {
    return (int)(fuzz_byte(data, size) % 12) - 2;      // -2 .. 9: a few outside 0..7
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    card_reset();
    now = 1000000;
    bool opened[8] = {false};
    for (unsigned ops = 0; size && ops < 64; ops++) {
        uint8_t op = fuzz_byte(&data, &size);
        now += (uint64_t)(op >> 4) * 150000;           // up to 2.25 s between operations
        card_fail((op & 0x08) && (op >> 7));
        switch (op & 7) {
        case 0: {
            // Two statements: in one expression the order of the two reads is the compiler's
            // choice, and GCC (the replay) and Clang (the fuzzer) chose differently.
            int flags = fuzz_byte(&data, &size);
            flags |= (fuzz_byte(&data, &size) & 0x80) << 1;
            char *p = take_path(&data, &size);
            int fd = p ? sftp_fs_open(p, flags) : -1;
            free(p);
            if ((fd < 0 && !failed(fd)) || fd > 7 || (fd >= 0 && opened[fd]))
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
            if (r != 0 && !failed(r))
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
                if (sub && r != 0 && !failed(r))
                    abort();
            } else {
                int fd = take_fd(&data, &size);
                uint32_t v = sub < 6 ? take_u32(&data, &size) : 0;
                r = sub == 4 ? sftp_fs_ftruncate(fd, v)
                    : sub == 5 ? sftp_fs_fsettime(fd, v)
                               : sftp_fs_fsetstat_check(fd);
                if ((r != 0 && !failed(r)) || (r == 0 && (fd < 0 || fd > 7 || !opened[fd])))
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
    card_fail(false);
    for (int fd = 0; fd < 8; fd++)
        if (opened[fd] && sftp_fs_close(fd) != 0)
            abort();
    if (files_busy())
        abort();                                        // a hold without its release
    return 0;
}
