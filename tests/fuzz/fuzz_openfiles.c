// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A native program's requests to core 0 (src/files/openfiles.c), any number, words and bytes, one after
// another over one program's open files, on a card in memory. Aborts if a request changes what only
// root may, answers with more than was asked for or outside the calls' promise, never ends, writes
// past the data, or leaves something open, or the card held, after the closes.

#include <stdlib.h>
#include <string.h>

#include "files/openfiles.h"
#include "fs/fs_backend.h"
#include "fs/fs_mem.h"
#include "fs/fs_table.h"

#include "ext4_model.h"
#include "fuzz.h"
#include "holds_count.h"

#define CAPACITY (64u * 1024)
#define GUARD 64u

static const fs_cred_t USER = { .uid = 1000, .gid = 1000 };

static fs_backend_t checked;

// Nothing a program does may succeed on a protected path (fuzz_sftp_fs.c has the same rule).
static fs_err_t check(const fs_cred_t *who, const char *path, fs_err_t err) {
    if (err == FS_OK && !fs_cred_is_root(who) && ext4_model_path_protected(path))
        abort();
    return err;
}

static fs_err_t c_open(fs_file_store_t *f, const fs_cred_t *who, const char *path, unsigned flags,
                       fs_key_t *key) {
    fs_err_t err = fs_mem_backend.open(f, who, path, flags, key);
    return flags & ~(FS_O_READ | FS_O_EXEC) ? check(who, path, err) : err;
}

static fs_err_t c_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    return check(who, path, fs_mem_backend.mkdir(who, path, flags));
}

static fs_err_t c_remove(const fs_cred_t *who, const char *path) {
    return check(who, path, fs_mem_backend.remove(who, path));
}

static fs_err_t c_replace(const fs_cred_t *who, const char *from, const char *to) {
    fs_err_t err = fs_mem_backend.replace(who, from, to);
    return strcmp(from, to) ? check(who, to, check(who, from, err)) : err;
}

static fs_err_t c_set_mode(const fs_cred_t *who, const char *path, unsigned mode) {
    return check(who, path, fs_mem_backend.set_mode(who, path, mode));
}

// The top and the protected directories are root's; anyone may write in /pub.
static void layout(void) {
    (void)fs_set_mode(&FS_SYSTEM, "/", 0755);
    (void)fs_mkdir(&FS_SYSTEM, "/sys");
    (void)fs_mkdir(&FS_SYSTEM, "/var");
    (void)fs_mkdir(&FS_SYSTEM, "/var/conf");
    (void)fs_mkdir(&FS_SYSTEM, "/pub");
    (void)fs_set_mode(&FS_SYSTEM, "/pub", 0777);
}

// Another card, with handles of the last one perhaps still open.
static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(CAPACITY);
    layout();
}

static void start(void) {
    checked = fs_mem_backend;
    checked.open = c_open;
    checked.mkdir = c_mkdir;
    checked.remove = c_remove;
    checked.replace = c_replace;
    checked.set_mode = c_set_mode;
    fs_init(&checked);
    card();
}

// Somebody works in /pub/c.
static bool busy(void *of, const char *path) {
    (void)of;
    return !strcmp(path, "/pub/c") || !strcmp(path, "/pub");
}

static uint32_t word(const uint8_t **data, size_t *size) {
    // Mostly small numbers, the ones that mean something; sometimes all 32 bits.
    uint8_t how = fuzz_byte(data, size);
    if (how < 0xF0)
        return how;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
        v = v << 8 | fuzz_byte(data, size);
    return v;
}

int LLVMFuzzerTestOneInput(const uint8_t *in, size_t size) {
    static openfiles_t c;
    static openfiles_paths_t paths;
    static uint8_t room[SOS_IO_MAX + GUARD];
    start();
    static openfiles_mark_path_t marks[OPENFILES_MARKS];
    if (!openfiles_begin(&c, &paths, &USER, "/pub"))
        abort();
    c.mark_paths = marks;
    c.busy = busy;
    while (size) {
        uint8_t op = fuzz_byte(&in, &size);
        if (op == 0xFF) {                       // the card is changed, or the next write fails
            static const fs_mem_op_t FAIL[] = { FS_MEM_WRITE, FS_MEM_SET_MODE, FS_MEM_REMOVE,
                                                FS_MEM_SEEK, FS_MEM_READDIR, FS_MEM_CLOSE };
            static const char *const TAKEN[] = { "/pub/a", "/pub/b" };
            static const char THEIRS[] = "theirs";
            uint8_t what = fuzz_byte(&in, &size);
            if (what < 6)
                fs_mem_fail(FAIL[what], 1, FS_IO);
            else if (what < 8)
                (void)fs_remove(&FS_ROOT, TAKEN[what - 6]);     // from its reader too
            else if (what == 8)
                card();
            else if (what < 11 && fs_mem_put(TAKEN[what - 9], THEIRS, sizeof THEIRS) == FS_OK)
                (void)fs_set_owner(&FS_SYSTEM, TAKEN[what - 9], 0, 0);      // another's in its place
            continue;
        }
        openfiles_req_t req = { .number = op < 0xF0 ? op % 24 : word(&in, &size) };
        for (int i = 0; i < 4; i++)
            req.arg[i] = word(&in, &size);
        // Flags worth having, more often than chance gives them.
        static const uint32_t FLAGS[] = {
            SOS_O_WRONLY | SOS_O_CREAT, SOS_O_RDWR | SOS_O_CREAT | SOS_O_TRUNC,
            SOS_O_RDWR | SOS_O_APPEND, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_APPEND,
            SOS_O_RDWR | SOS_O_CREAT | SOS_O_EXCL, SOS_O_WRONLY | SOS_O_TRUNC,
            SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL | SOS_O_UNFINISHED,
        };
        if (req.number == SOS_CALL_RENAME_AS && req.arg[1] < 8)
            req.arg[1] = (req.arg[1] & 3) * SOS_RENAME_NEW | SOS_RENAME_PERM(req.arg[1] >> 2);
        if (req.number == SOS_CALL_OPEN && req.arg[0] >= 4 && req.arg[0] < 11)
            req.arg[0] = FLAGS[req.arg[0] - 4];
        uint8_t n = fuzz_byte(&in, &size);
        req.len = n < 0xF0 ? n : word(&in, &size);
        memset(room, 0xA5, sizeof room);
        size_t give = req.len < size ? req.len : size;
        give = give < SOS_IO_MAX ? give : SOS_IO_MAX;
        memcpy(room, in, give);
        in += give;
        size -= give;

        openfiles_ans_t ans;
        unsigned passes = 0;
        while (!openfiles_serve(&c, &req, room, &ans))
            if (++passes > OPENFILES_GAP_MAX / SOS_IO_MAX + 1 || req.number != SOS_CALL_WRITE)
                abort();
        uint32_t asked = req.number == SOS_CALL_READ || req.number == SOS_CALL_READDIR ||
                         req.number == SOS_CALL_FSTAT || req.number == SOS_CALL_MKDIR_STAT ? req.arg[1]
                       : req.number == SOS_CALL_STAT  ? req.arg[0]
                       : req.number == SOS_CALL_LSEEK ? 8 : 0;
        if (ans.len > asked || ans.len > SOS_IO_MAX || (ans.value < 0 && ans.len))
            abort();
        // Every number but those of refusals made before the layer is asked has the layer's error with it.
        bool own = ans.value >= 0 || ans.value == -SOS_EBADF || ans.value == -SOS_EINVAL ||
                   ans.value == -SOS_EMFILE || ans.value == -SOS_ENFILE || ans.value == -SOS_EFBIG || ans.value == -SOS_ENOSYS ||
                   ans.value == -SOS_ENAMETOOLONG || ans.value == -SOS_ENOENT || ans.value == -SOS_EISDIR ||
                   ans.value == -SOS_EEXIST || ans.value == -SOS_ESTALE;
        if (ans.err == FS_OK ? !own : ans.value >= 0 || -openfiles_errno(ans.err) != ans.value)
            abort();
        if (ans.value < -SOS_ESTALE || (ans.value > 0 && req.number == SOS_CALL_WRITE &&
                                        (uint32_t)ans.value > req.len))
            abort();
        for (size_t i = SOS_IO_MAX; i < sizeof room; i++)
            if (room[i] != 0xA5)
                abort();
    }
    fs_err_t err;
    int closes = 0;
    while (openfiles_close_one(&c, &err))
        if (++closes > OPENFILES_FILES + OPENFILES_DIRS + OPENFILES_MARKS)
            abort();
    if (fs_table_in_use() || holds_out)
        abort();
    return 0;
}
