// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The C library's system layer over the firmware's calls (src/native/abi.h), and what begins and ends a
// program that uses the library, for its own start.c. What SOS has none of (processes, links, owners) fails with ENOSYS.

#define _GNU_SOURCE                     // renameat2()
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "heap/use.h"
#include "native/abi.h"
#include "net/progconn_abi.h"
#include "start.h"

// The numbers that go to and from the firmware as they are: its interface (native/abi.h) is a promise of its own, and musl's
// headers are another's. The structures (stat, dirent, times) are filled below field by field.
#define SAME(musls, soss) _Static_assert((musls) == (soss), #musls " is another number in SOS")
SAME(O_RDONLY, SOS_O_RDONLY); SAME(O_WRONLY, SOS_O_WRONLY); SAME(O_RDWR, SOS_O_RDWR); SAME(O_CREAT, SOS_O_CREAT);
SAME(O_EXCL, SOS_O_EXCL); SAME(O_TRUNC, SOS_O_TRUNC); SAME(O_APPEND, SOS_O_APPEND); SAME(SEEK_SET, SOS_SEEK_SET);
SAME(SEEK_CUR, SOS_SEEK_CUR); SAME(SEEK_END, SOS_SEEK_END); SAME(F_OK, SOS_F_OK); SAME(X_OK, SOS_X_OK); SAME(W_OK, SOS_W_OK);
SAME(R_OK, SOS_R_OK); SAME(S_IFDIR, SOS_S_IFDIR); SAME(S_IFREG, SOS_S_IFREG); SAME(S_IFLNK, SOS_S_IFLNK);
SAME(DT_UNKNOWN, SOS_DT_OTHER); SAME(DT_DIR, SOS_DT_DIR); SAME(DT_REG, SOS_DT_REG); SAME(DT_LNK, SOS_DT_LNK);
SAME(ENOENT, SOS_ENOENT); SAME(EIO, SOS_EIO); SAME(EBADF, SOS_EBADF); SAME(ENOMEM, SOS_ENOMEM); SAME(EACCES, SOS_EACCES);
SAME(EFAULT, SOS_EFAULT); SAME(EBUSY, SOS_EBUSY); SAME(EEXIST, SOS_EEXIST); SAME(ENOTDIR, SOS_ENOTDIR);
SAME(EISDIR, SOS_EISDIR); SAME(EINVAL, SOS_EINVAL); SAME(ENFILE, SOS_ENFILE); SAME(EMFILE, SOS_EMFILE);
SAME(EFBIG, SOS_EFBIG); SAME(ENOSPC, SOS_ENOSPC); SAME(EROFS, SOS_EROFS); SAME(ENAMETOOLONG, SOS_ENAMETOOLONG);
SAME(ENOSYS, SOS_ENOSYS); SAME(ENOTEMPTY, SOS_ENOTEMPTY); SAME(ESTALE, SOS_ESTALE); SAME(EAGAIN, SOS_EAGAIN);
SAME(ENOTTY, SOS_ENOTTY); SAME(ERANGE, SOS_ERANGE);
_Static_assert(sizeof(off_t) == 8 && sizeof(time_t) == 8, "the firmware's offsets and times have 64 bits");

extern char **__environ;

// errno, by its two names in musl (its headers' and its own files').
int *__errno_location(void) {
    static int number;
    return &number;
}
__attribute__((visibility("hidden"))) int *___errno_location(void) { return __errno_location(); }

static int call(int number, int a, int b, int c, int d) {
    register int r0 __asm__("r0") = a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r3 __asm__("r3") = d;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return r0;
}

static int result(int r) {
    if (r >= 0)
        return r;
    errno = -r;
    return -1;
}

static int on_path(int number, const char *path, int c, int d) {
    return result(call(number, (int)path, (int)strlen(path), c, d));
}

// --- files ---

// SOS gives a program six open files; programs may want more (a compiler's nested headers). So a program's files are this
// table's, and when SOS has no place left, the file that is only read and was used the longest time ago is put aside: closed,
// and opened again at its place when it's next used. If it has changed by then, that use fails with ESTALE.
#define FILES 64
#define ASIDE (-1)

static struct {
    char *path;             // of one that is only read or was opened to append, to open it again; or `gone`
    int number;             // SOS's, or ASIDE
    unsigned open;          // how many file numbers it has; 0: a free place
    unsigned used;          // `clock_` at its last use
    int flags;              // open()'s; 0: only read, can be put aside
    char append;            // O_APPEND came later, by fcntl(): SOS doesn't know
    char gone;              // the path was removed while the file was open, which SOS refuses: close() does it
    off_t at;               // while aside, with what the file was then
    sos_stat_t was;
} files[FILES];
static unsigned clock_;

// What a program's file number leads to: dup() makes a second one for the same file, with the same place in it.
#define TERMINAL FILES      // + 0, 1 or 2: SOS's own, the terminal or a pipe
static unsigned char leads_to[FILES];       // 0: as at the start; CLOSED; or a file, or TERMINAL + n, and 1
#define CLOSED 255
_Static_assert(TERMINAL + 3 < CLOSED, "each has a value");

static int file_of(int fd) {
    int to = fd < 0 || fd >= FILES ? CLOSED : leads_to[fd];
    return to == CLOSED ? -1 : to ? to - 1 : fd < 3 ? TERMINAL + fd : -1;
}

// The lowest free number that isn't below `fd`, or an error below zero.
static int free_number(int fd) {
    while (fd < FILES && file_of(fd) >= 0)
        fd++;
    return fd < FILES ? fd : -EMFILE;
}

// Closed at SOS, with what is needed to open it again. 0, or an error below zero.
static int close_for_now(int f) {
    files[f].at = 0;
    int r = call(SOS_CALL_LSEEK, files[f].number, (int)&files[f].at, SEEK_CUR, 0);
    if (r >= 0)
        r = call(SOS_CALL_FSTAT, files[f].number, (int)&files[f].was, sizeof files[f].was, 0);
    if (r < 0)
        return r;
    call(SOS_CALL_CLOSE, files[f].number, 0, 0, 0);
    files[f].number = ASIDE;
    return 0;
}

static int put_aside(void) {
    for (uint64_t failed = 0;;) {               // files SOS says nothing of any more (another user took them over): not these
        int old = -1;
        for (int i = 0; i < FILES; i++)
            if (files[i].open && files[i].path && !files[i].flags && !files[i].gone && files[i].number != ASIDE && !(failed >> i & 1) &&
                (old < 0 || clock_ - files[i].used > clock_ - files[old].used))
                old = i;
        if (old < 0)
            return 0;
        if (!close_for_now(old))
            return 1;
        failed |= (uint64_t)1 << old;
    }
}
_Static_assert(FILES <= 64, "a bit for each");

static int open_number(const char *path, int flags, int mode) {
    int r;
    do
        r = call(SOS_CALL_OPEN, (int)path, (int)strlen(path), flags, mode);
    while (r == -EMFILE && put_aside());
    return r;
}

// SOS's number for a file, or an error below zero.
static int number_of(int f) {
    if (f < 0)
        return -EBADF;
    if (f >= TERMINAL)
        return f - TERMINAL;
    files[f].used = ++clock_;
    if (files[f].number != ASIDE)
        return files[f].number;
    int r = open_number(files[f].path, files[f].flags, 0);
    if (r < 0)
        return r;
    sos_stat_t is = {0};
    off_t at = files[f].at;
    int bad = call(SOS_CALL_FSTAT, r, (int)&is, sizeof is, 0);
    if (bad >= 0 && (is.ino != files[f].was.ino || is.gen != files[f].was.gen ||
                     (!files[f].flags && (is.size != files[f].was.size || is.mtime != files[f].was.mtime ||
                                          is.mtime_nsec != files[f].was.mtime_nsec))))
        bad = -ESTALE;
    if (bad >= 0)
        bad = call(SOS_CALL_LSEEK, r, (int)&at, SEEK_SET, 0);
    if (bad < 0) {
        call(SOS_CALL_CLOSE, r, 0, 0, 0);
        return bad;
    }
    return files[f].number = r;
}

int open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    int fd = free_number(0), f = 0;
    if (fd < 0)
        return result(fd);
    while (files[f].open)                   // there are as many places as numbers
        f++;
    // These say nothing here: no program starts another, and offsets have 64 bits.
    flags &= ~(O_CLOEXEC | O_LARGEFILE | O_NOCTTY);
    int r = open_number(path, flags, mode);
    if (r < 0)
        return result(r);
    files[f].number = r;
    files[f].open = 1;
    files[f].used = ++clock_;
    files[f].flags = flags & (O_WRONLY | O_RDWR | O_APPEND);
    files[f].append = files[f].gone = 0;
    // Without memory for the path it stays open. No program changes its directory, so a relative one will do.
    files[f].path = flags == O_RDONLY || (flags & O_APPEND) ? strdup(path) : NULL;
    leads_to[fd] = (unsigned char)(f + 1);
    return fd;
}

// A connection's handle (net/progconn_abi.h), which read(), write() and close() take as they take a file's number.
static int is_connection(int fd) { return fd >= SOS_CONN_FIRST && fd < SOS_CONN_FIRST + SOS_CONN_MAX; }
_Static_assert(FILES <= SOS_CONN_FIRST, "no file has a connection's number");

static int close_file(int f) {
    int r = files[f].number == ASIDE ? 0 : call(SOS_CALL_CLOSE, files[f].number, 0, 0, 0);
    if (files[f].gone)
        call(SOS_CALL_UNLINK, (int)files[f].path, (int)strlen(files[f].path), 0, 0);
    files[f].gone = 0;
    free(files[f].path);
    files[f].path = NULL;
    return r;
}

int close(int fd) {
    if (is_connection(fd))
        return result(call(SOS_CALL_CLOSE, fd, 0, 0, 0));
    int f = file_of(fd);
    if (f < 0)
        return result(-EBADF);
    leads_to[fd] = CLOSED;                  // SOS doesn't close the terminal's: they are closed for this program
    return f >= TERMINAL || --files[f].open ? 0 : result(close_file(f));
}

// `to`, which is free, leads where `fd` does.
static int also(int fd, int to) {
    int f = file_of(fd);
    if (f < 0 || to < 0)
        return result(f < 0 ? -EBADF : to);
    if (f < TERMINAL)
        files[f].open++;
    leads_to[to] = (unsigned char)(f + 1);
    return to;
}

int dup(int fd) { return also(fd, free_number(0)); }

int dup2(int fd, int to) {
    if (file_of(fd) < 0 || to < 0 || to >= FILES)
        return result(-EBADF);
    if (fd == to)
        return to;
    int e = errno;
    close(to);                              // whether that fails isn't said
    errno = e;
    return also(fd, to);
}

int dup3(int fd, int to, int flags) {
    return fd == to || (flags & ~O_CLOEXEC) ? result(-EINVAL) : dup2(fd, to);
}
__attribute__((visibility("hidden"))) int __dup3(int fd, int to, int flags) { return dup3(fd, to, flags); }

// The file that was opened last is `path`, which SOS doesn't remove while it is open: it goes with it (tmpfile()).
__attribute__((visibility("hidden"))) int __gone_at_close(const char *path) {
    for (int i = 0; i < FILES; i++)
        if (files[i].open && files[i].used == clock_ && !files[i].path && (files[i].path = strdup(path)))
            return files[i].gone = 1;
    return 0;
}

static int on_file(int number, int fd, int b, int c, int d) {
    int n = is_connection(fd) && (number == SOS_CALL_READ || number == SOS_CALL_WRITE) ? fd : number_of(file_of(fd));
    return n < 0 ? n : call(number, n, b, c, d);
}

// Is file i the one that `is` tells of? `aside`: only one that was put aside is asked for, which costs no call.
static int same_file(int i, const sos_stat_t *is, int aside) {
    if (!files[i].open || !files[i].path || files[i].gone)
        return 0;
    sos_stat_t its = files[i].was;
    if (files[i].number != ASIDE && (aside || call(SOS_CALL_FSTAT, files[i].number, (int)&its, sizeof its, 0) < 0))
        return 0;
    return its.ino == is->ino && its.gen == is->gen;
}

// Before a file is removed or another takes its name: when it was put aside it is opened again, so that SOS knows that it is
// open and decides. -1: it can't be, and is in use all the same. Files below a directory that gets another name aren't found.
static int open_again(const char *path) {
    int i = 0;
    while (i < FILES && !(files[i].open && files[i].number == ASIDE))
        i++;
    sos_stat_t is = {0};
    if (i == FILES || call(SOS_CALL_STAT, (int)path, (int)strlen(path), (int)&is, sizeof is) < 0)
        return 0;
    for (; i < FILES; i++)
        if (same_file(i, &is, 1) && number_of(i) == -EMFILE) {
            errno = EBUSY;
            return -1;
        }
    return 0;
}

// After a rename: the name by which a file is opened again when it was put aside.
static void has_name(const char *path) {
    int i = 0, e = errno;
    while (i < FILES && !(files[i].open && files[i].path))
        i++;
    sos_stat_t is = {0};
    if (i == FILES || call(SOS_CALL_STAT, (int)path, (int)strlen(path), (int)&is, sizeof is) < 0)
        return;
    for (; i < FILES; i++) {
        char *name = same_file(i, &is, 0) ? strdup(path) : NULL;
        if (name) {
            free(files[i].path);
            files[i].path = name;
        }
    }
    errno = e;
}

// attributes.c's
__attribute__((visibility("hidden"))) int __set_date(const char *path, uint32_t sec, uint32_t nsec) {
    sos_stat_t had = {0}, has = {0};
    int n = (int)strlen(path);
    call(SOS_CALL_STAT, (int)path, n, (int)&had, sizeof had);
    if (on_path(SOS_CALL_UTIMENS, path, (int)sec, (int)nsec) < 0)
        return -1;
    // One that was put aside, and hasn't changed until now, isn't changed for its reader by this either.
    if (call(SOS_CALL_STAT, (int)path, n, (int)&has, sizeof has) >= 0)
        for (int i = 0; i < FILES; i++)
            if (files[i].number == ASIDE && same_file(i, &has, 1) && files[i].was.mtime == had.mtime && files[i].was.mtime_nsec == had.mtime_nsec) {
                files[i].was.mtime = has.mtime;
                files[i].was.mtime_nsec = has.mtime_nsec;
            }
    return 0;
}
__attribute__((visibility("hidden"))) int __on_file(int number, int fd, int b, int c, int d) {
    return result(on_file(number, fd, b, c, d));
}

int fsync(int fd) { return result(on_file(SOS_CALL_FSYNC, fd, 0, 0, 0)); }
int isatty(int fd) { return on_file(SOS_CALL_ISATTY, fd, 0, 0, 0) > 0; }
int unlink(const char *path) {
    return open_again(path) < 0 ? -1 : on_path(SOS_CALL_UNLINK, path, 0, 0);
}
int rmdir(const char *path) { return on_path(SOS_CALL_RMDIR, path, 0, 0); }
int mkdir(const char *path, mode_t mode) { return on_path(SOS_CALL_MKDIR, path, (int)mode, 0); }
int chmod(const char *path, mode_t mode) { return on_path(SOS_CALL_CHMOD, path, (int)mode, 0); }
int access(const char *path, int how) { return on_path(SOS_CALL_ACCESS, path, how, 0); }

ssize_t read(int fd, void *to, size_t n) {
    return result(on_file(SOS_CALL_READ, fd, (int)to, (int)n, 0));
}

// All of it: a call moves 4096 bytes at most, and callers seldom expect a short write.
ssize_t write(int fd, const void *from, size_t n) {
    size_t done = 0;
    int f = file_of(fd);
    if (f >= 0 && f < TERMINAL && files[f].append) {
        off_t at = 0;
        on_file(SOS_CALL_LSEEK, fd, (int)&at, SEEK_END, 0);
    }
    do {
        int r = on_file(SOS_CALL_WRITE, fd, (int)from + (int)done, (int)(n - done), 0);
        if (r < 0 && !done)
            return result(r);
        if (r <= 0)
            break;
        done += (size_t)r;
    } while (done < n);
    return (ssize_t)done;
}

off_t lseek(int fd, off_t offset, int whence) {
    return result(on_file(SOS_CALL_LSEEK, fd, (int)&offset, whence, 0)) < 0 ? -1 : offset;
}
__attribute__((visibility("hidden"))) off_t __lseek(int fd, off_t offset, int whence) { return lseek(fd, offset, whence); }

static int stat_done(int r, const sos_stat_t *from, struct stat *to) {
    if (result(r) < 0)
        return -1;
    memset(to, 0, sizeof *to);
    to->st_ino = from->ino;
    to->st_mode = (mode_t)from->mode;
    to->st_nlink = 1;
    to->st_uid = (uid_t)from->uid;
    to->st_gid = (gid_t)from->gid;
    to->st_size = (off_t)from->size;
    to->st_blksize = SOS_IO_MAX;
    to->st_blocks = (unsigned long)((from->size + 511) / 512);
    to->st_mtim.tv_sec = to->st_atim.tv_sec = to->st_ctim.tv_sec = (time_t)from->mtime;
    to->st_mtim.tv_nsec = to->st_atim.tv_nsec = to->st_ctim.tv_nsec = (long)from->mtime_nsec;
    return 0;
}

int stat(const char *path, struct stat *to) {
    sos_stat_t s = {0};
    return stat_done(call(SOS_CALL_STAT, (int)path, (int)strlen(path), (int)&s, sizeof s), &s, to);
}

int lstat(const char *path, struct stat *to) { return stat(path, to); }

int fstat(int fd, struct stat *to) {
    if (file_of(fd) >= TERMINAL) {              // or a pipe
        memset(to, 0, sizeof *to);
        to->st_mode = isatty(fd) ? S_IFCHR | 0600 : S_IFIFO | 0600;
        return 0;
    }
    sos_stat_t s = {0};
    return stat_done(on_file(SOS_CALL_FSTAT, fd, (int)&s, sizeof s, 0), &s, to);
}

// SOS knows since open() that every write goes to the end, and can't be told otherwise: the file is opened again without it.
static int without_append(int f) {
    int r = files[f].path ? close_for_now(f) : -ENOMEM;     // open() had none for its path
    if (r < 0)
        return r;
    files[f].flags &= ~O_APPEND;
    r = number_of(f);
    if (r >= 0)
        return 0;
    files[f].flags |= O_APPEND;             // as it was
    number_of(f);
    return r;
}

// How a file was opened, whether every write goes to its end, and copies of its number. No program starts another: FD_CLOEXEC
// says nothing.
int fcntl(int fd, int what, ...) {
    va_list ap;
    int f = file_of(fd), n = number_of(f);
    if (n < 0)
        return result(n);
    va_start(ap, what);
    n = what == F_SETFL || what == F_DUPFD || what == F_DUPFD_CLOEXEC ? va_arg(ap, int) : 0;
    va_end(ap);
    switch (what) {
    case F_GETFD:
    case F_SETFD:
        return 0;
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        return n < 0 || n >= FILES ? result(-EINVAL) : also(fd, free_number(n));
    case F_GETFL:
        return f >= TERMINAL ? O_RDWR : files[f].flags | (files[f].append ? O_APPEND : 0);
    case F_SETFL:
        if (f >= TERMINAL)
            return 0;
        if (files[f].flags & O_APPEND)
            return n & O_APPEND ? 0 : result(without_append(f));
        files[f].append = (n & O_APPEND) != 0;
        return 0;
    }
    return result(-EINVAL);
}

char *getcwd(char *to, size_t size) {
    char *made = NULL;
    if (!to) {
        size = size ? size : SOS_PATH_MAX + 1;
        to = made = malloc(size);
        if (!to)
            return NULL;
    }
    if (result(call(SOS_CALL_GETCWD, (int)to, (int)size, 0, 0)) >= 0)
        return to;
    free(made);
    return NULL;
}

// A file's mode, or -1.
static int mode_of(const char *path) {
    sos_stat_t s = {0};
    return result(call(SOS_CALL_STAT, (int)path, (int)strlen(path), (int)&s, sizeof s)) < 0 ? -1 : (int)s.mode;
}

int remove(const char *path) {
    int mode = mode_of(path);
    if (mode < 0)
        return -1;
    return S_ISDIR(mode) ? rmdir(path) : unlink(path);
}

int getpid(void) { return 1; }          // one program runs at a time

_Static_assert(PATH_MAX == SOS_PATH_MAX + 1, "realpath() fills a buffer of PATH_MAX");
// Without links, a path's one form is the absolute one without "." and "..".
char *realpath(const char *path, char *to) {
    if (mode_of(path) < 0)
        return NULL;
    char *out = to ? to : malloc(2 * (SOS_PATH_MAX + 1));
    if (!out)
        return NULL;
    size_t n = 0;
    if (path[0] != '/') {
        if (!getcwd(out, SOS_PATH_MAX + 1)) {
            if (!to)
                free(out);
            return NULL;
        }
        n = strlen(out);
        while (n && out[n - 1] == '/')
            n--;
    }
    while (*path) {
        while (*path == '/')
            path++;
        size_t len = strcspn(path, "/");
        if (len == 2 && path[0] == '.' && path[1] == '.') {
            while (n && out[--n] != '/')
                ;
        } else if (len && !(len == 1 && path[0] == '.')) {
            if (n + 1 + len > SOS_PATH_MAX) {
                if (!to)
                    free(out);
                errno = ENAMETOOLONG;
                return NULL;
            }
            out[n++] = '/';
            memcpy(out + n, path, len);
            n += len;
        }
        path += len;
    }
    if (!n)
        out[n++] = '/';
    out[n] = '\0';
    return out;
}

static int rename_as(int number, const char *old, const char *new, unsigned flags) {
    if (open_again(new) < 0)
        return -1;
    int r = result(call(number, (int)old, (int)strlen(old), (int)new, (int)(strlen(new) | flags)));
    if (r >= 0)
        has_name(new);
    return r;
}

int rename(const char *old, const char *new) { return rename_as(SOS_CALL_RENAME, old, new, 0); }

// Only from the working directory: no program has a directory as a file.
int renameat2(int from, const char *old, int to, const char *new, unsigned flags) {
    if (from != AT_FDCWD || to != AT_FDCWD || (flags & ~(unsigned)RENAME_NOREPLACE)) {
        errno = EINVAL;
        return -1;
    }
    if (strlen(new) > SOS_PATH_LONG) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return flags ? rename_as(SOS_CALL_RENAME_AS, old, new, SOS_RENAME_NEW) : rename(old, new);
}

// --- directories ---

struct __dirstream {
    int number;
    int at, end;
    struct dirent entry;
    _Alignas(4) char buf[1024];
};

DIR *opendir(const char *path) {
    DIR *dir = calloc(1, sizeof *dir);
    if (!dir)
        return NULL;
    dir->number = on_path(SOS_CALL_OPENDIR, path, 0, 0);
    if (dir->number >= 0)
        return dir;
    free(dir);
    return NULL;
}

struct dirent *readdir(DIR *dir) {
    if (dir->at >= dir->end) {
        dir->at = 0;
        dir->end = result(call(SOS_CALL_READDIR, dir->number, (int)dir->buf, sizeof dir->buf, 0));
        if (dir->end <= 0) {
            dir->end = 0;
            return NULL;
        }
    }
    const sos_dirent_t *e = (const void *)(dir->buf + dir->at);
    dir->at += e->bytes;
    dir->entry.d_type = e->kind == SOS_DT_DIR ? DT_DIR : e->kind == SOS_DT_REG ? DT_REG
                      : e->kind == SOS_DT_LNK ? DT_LNK : DT_UNKNOWN;
    dir->entry.d_reclen = sizeof dir->entry;
    dir->entry.d_ino = 1;                   // SOS doesn't say it here, and 0 is an entry that isn't one
    strlcpy(dir->entry.d_name, (const char *)e + e->name_at, sizeof dir->entry.d_name);
    return &dir->entry;
}

int closedir(DIR *dir) {
    int r = result(call(SOS_CALL_CLOSEDIR, dir->number, 0, 0, 0));
    free(dir);
    return r;
}

// --- time ---

int gettimeofday(struct timeval *restrict tv, void *restrict tz) {
    int64_t us;
    (void)tz;
    if (result(call(SOS_CALL_TIME, (int)&us, 0, 0, 0)) < 0)
        return -1;
    tv->tv_sec = (time_t)(us / 1000000);
    tv->tv_usec = (suseconds_t)(us % 1000000);
    return 0;
}

time_t time(time_t *to) {
    struct timeval tv;
    time_t t = gettimeofday(&tv, NULL) < 0 ? (time_t)-1 : tv.tv_sec;
    if (to)
        *to = t;
    return t;
}

static int64_t since_start(void) {
    int64_t us = 0;
    call(SOS_CALL_CLOCK, (int)&us, 0, 0, 0);
    return us;
}

int clock_gettime(clockid_t id, struct timespec *to) {
    int64_t us = 0;
    if (id == CLOCK_MONOTONIC)
        us = since_start();
    else if (id != CLOCK_REALTIME)
        return result(-EINVAL);
    else if (result(call(SOS_CALL_TIME, (int)&us, 0, 0, 0)) < 0)
        return -1;
    to->tv_sec = (time_t)(us / 1000000);
    to->tv_nsec = (long)(us % 1000000) * 1000;
    return 0;
}

static int64_t started_at;

clock_t clock(void) { return (clock_t)(since_start() - started_at); }

static void pause_us(uint64_t us) { call(SOS_CALL_SLEEP, (int)(uint32_t)us, (int)(us >> 32), 0, 0); }

// For the names of tmpfile() and tmpnam(), which don't ask whether it failed: without a calendar, the time since the start.
__attribute__((visibility("hidden"))) int __clock_gettime(clockid_t id, struct timespec *to) {
    return clock_gettime(id, to) ? clock_gettime(CLOCK_MONOTONIC, to) : 0;
}

int nanosleep(const struct timespec *want, struct timespec *left) {
    if (want->tv_sec < 0 || want->tv_nsec < 0 || want->tv_nsec > 999999999)
        return result(-EINVAL);
    long long s = want->tv_sec < 1LL << 40 ? want->tv_sec : 1LL << 40;      // 35,000 years do, and don't overflow
    pause_us((uint64_t)s * 1000000 + (uint32_t)(want->tv_nsec + 999) / 1000);
    if (left)
        left->tv_sec = left->tv_nsec = 0;
    return 0;
}

int usleep(unsigned us) {
    pause_us(us);
    return 0;
}

unsigned sleep(unsigned s) {
    pause_us((uint64_t)s * 1000000);
    return 0;
}

// --- memory ---

struct __sos_use __sos_use;
_Static_assert(offsetof(struct __sos_use, most) == offsetof(sos_use_t, most) && offsetof(struct __sos_use, to) == offsetof(sos_use_t, to) &&
               sizeof(sos_use_t) == SOS_USE_BYTES, "as SOS reads it");

static uint32_t wanted;                     // how far __sbrk() would have had to go, the last time that it couldn't

__attribute__((visibility("hidden"))) void *__sbrk(intptr_t more) {
    static uint32_t end, cleared;           // SOS clears the heap as far as it is asked to; behind `cleared` it is nobody's
    if (!__sos_use.to) {
        uint32_t room[2];
        int to = call(SOS_CALL_HEAP, (int)room, (int)&__sos_use, SOS_USE_BYTES, (int)SOS_HEAP_ASKS);
        if (to < 0) {
            errno = ENOMEM;
            return (void *)-1;
        }
        __sos_use.to = (room[0] + 7) & ~7u;
        end = room[1];
        cleared = to ? (uint32_t)to : end;      // 0: a SOS that clears all of it before the start
    }
    uint32_t was = __sos_use.to;
    if (more < 0 || was > end || (uint32_t)more > end - was) {
        if (more > 0)
            wanted = (uint32_t)more > UINT32_MAX - was ? UINT32_MAX : was + (uint32_t)more;
        errno = ENOMEM;
        return (void *)-1;
    }
    if (was + (uint32_t)more > cleared) {
        int to = call(SOS_CALL_HEAP_TO, (int)(was + (uint32_t)more), 0, 0, 0);
        if (to < 0 || (uint32_t)to < was + (uint32_t)more) {
            errno = ENOMEM;
            return (void *)-1;
        }
        cleared = (uint32_t)to;
    }
    __sos_use.to = was + (uint32_t)more;
    return (void *)was;
}

// SOS refuses it as well. But if the program fails then, it can say what was asked for.
__attribute__((visibility("hidden"))) void __refused(uint32_t to) {
    if (to || wanted)
        call(SOS_CALL_HEAP_TO, (int)(to ? to : wanted), 0, 0, 0);
}

void *sbrk(intptr_t more) {
    void *p = __sbrk(more);
    if (p == (void *)-1 && more > 0)
        __refused(0);
    return p;
}

// --- the start and the end ---

__attribute__((noreturn)) void _exit(int status) {
    for (int i = 0; i < FILES; i++)
        if (files[i].gone)
            close_file(i);
    for (;;)
        call(SOS_CALL_EXIT, status, 0, 0, 0);
}

__attribute__((noreturn)) void _Exit(int status) { _exit(status); }

// musl's atexit.c and stdio have these when they are in the program.
static void nothing(void) {}
__attribute__((weak, alias("nothing"), visibility("hidden"))) void __funcs_on_exit(void);
__attribute__((weak, alias("nothing"), visibility("hidden"))) void __stdio_exit(void);

static void (*end_program)(void);           // the program's destructors

__attribute__((noreturn)) void exit(int status) {
    __funcs_on_exit();
    if (end_program)                        // after everything atexit() was given, as in musl
        end_program();
    __stdio_exit();
    _exit(status);
}

__attribute__((noreturn)) void abort(void) { _exit(134); }       // what a shell shows for SIGABRT elsewhere

void __sos_start(const struct __sos_start *p) {
    __environ = p->envp;
    started_at = since_start();
    end_program = p->end;
    p->begin(p->argc, p->argv, p->envp);
    exit(p->main(p->argc, p->argv, p->envp));
}
