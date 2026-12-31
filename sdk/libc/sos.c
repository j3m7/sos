// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The C library's system layer over the firmware's calls (src/native/abi.h), and the startup code of a
// program that uses the library. What SOS has none of (processes, links, owners) fails with ENOSYS.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "native/abi.h"

#define EOVERFLOW_ 75       // Linux's number; the library's errno.h has none

int main(int argc, char **argv, char **envp);
__attribute__((noreturn)) void __libc_finalize_and_exit(int status);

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

// SOS gives a program six open files; programs may want more (a compiler's nested headers). So a program's file
// numbers are this table's, and when SOS has no place left, the file that is only read and was used the longest
// time ago is put aside: closed, and opened again at its place when it's next used. If it has changed by then,
// that use fails with ESTALE.
#define FILES 64
#define ASIDE (-1)

static struct {
    char *path;             // set: only read, can be put aside
    int number;             // SOS's, or ASIDE
    unsigned short open;    // how often it's to be closed; 0: a free place
    unsigned used;          // `clock_` at its last use
    off64_t at;             // while aside, with what the file was then
    sos_stat_t was;
} files[FILES];
static unsigned clock_;

static int put_aside(void) {
    int old = -1;
    for (int i = 3; i < FILES; i++)
        if (files[i].open && files[i].path && files[i].number != ASIDE &&
            (old < 0 || clock_ - files[i].used > clock_ - files[old].used))
            old = i;
    if (old < 0)
        return 0;
    files[old].at = 0;
    if (call(SOS_CALL_LSEEK, files[old].number, (int)&files[old].at, SEEK_CUR, 0) < 0 ||
        call(SOS_CALL_FSTAT, files[old].number, (int)&files[old].was, sizeof files[old].was, 0) < 0)
        return 0;
    call(SOS_CALL_CLOSE, files[old].number, 0, 0, 0);
    files[old].number = ASIDE;
    return 1;
}

static int open_number(const char *path, int flags, int mode) {
    int r;
    do
        r = call(SOS_CALL_OPEN, (int)path, (int)strlen(path), flags, mode);
    while (r == -EMFILE && put_aside());
    return r;
}

// SOS's number for a program's, or an error below zero.
static int number_of(int fd) {
    if (fd >= 0 && fd < 3)
        return fd;
    if (fd < 0 || fd >= FILES || !files[fd].open)
        return -EBADF;
    files[fd].used = ++clock_;
    if (files[fd].number != ASIDE)
        return files[fd].number;
    int r = open_number(files[fd].path, O_RDONLY, 0);
    if (r < 0)
        return r;
    sos_stat_t is = {0};
    off64_t at = files[fd].at;
    int bad = call(SOS_CALL_FSTAT, r, (int)&is, sizeof is, 0);
    if (bad >= 0 && (is.ino != files[fd].was.ino || is.size != files[fd].was.size || is.mtime != files[fd].was.mtime ||
                     is.mtime_nsec != files[fd].was.mtime_nsec))
        bad = -ESTALE;
    if (bad >= 0)
        bad = call(SOS_CALL_LSEEK, r, (int)&at, SEEK_SET, 0);
    if (bad < 0) {
        call(SOS_CALL_CLOSE, r, 0, 0, 0);
        return bad;
    }
    return files[fd].number = r;
}

int open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    int fd = 3;
    while (fd < FILES && files[fd].open)
        fd++;
    if (fd == FILES)
        return result(-EMFILE);
    // These say nothing here: no program starts another, and offsets have 64 bits.
    flags &= ~(O_CLOEXEC | O_LARGEFILE | O_NOCTTY);
    int r = open_number(path, flags, mode);
    if (r < 0)
        return result(r);
    files[fd].number = r;
    files[fd].open = 1;
    files[fd].used = ++clock_;
    // Without memory for the path it stays open. No program changes its directory, so a relative one will do.
    files[fd].path = flags == O_RDONLY ? strdup(path) : NULL;
    return fd;
}

// A copy of a file number is the same number, closed as often as it was given out. That is what a copy is
// elsewhere too, but for its number: both share the place in the file.
int dup(int fd) {
    if (fd < 3 || fd >= FILES || !files[fd].open)
        return result(-EBADF);
    if (files[fd].open == 0xffff)
        return result(-EMFILE);
    files[fd].open++;
    return fd;
}

int close(int fd) {
    if (fd >= 0 && fd < 3)
        return result(call(SOS_CALL_CLOSE, fd, 0, 0, 0));
    if (fd < 0 || fd >= FILES || !files[fd].open)
        return result(-EBADF);
    if (--files[fd].open)
        return 0;
    free(files[fd].path);
    files[fd].path = NULL;
    return files[fd].number == ASIDE ? 0 : result(call(SOS_CALL_CLOSE, files[fd].number, 0, 0, 0));
}

static int on_file(int number, int fd, int b, int c, int d) {
    int n = number_of(fd);
    return n < 0 ? n : call(number, n, b, c, d);
}

int fsync(int fd) { return result(on_file(SOS_CALL_FSYNC, fd, 0, 0, 0)); }
int isatty(int fd) { return on_file(SOS_CALL_ISATTY, fd, 0, 0, 0) > 0; }
int unlink(const char *path) { return on_path(SOS_CALL_UNLINK, path, 0, 0); }
int rmdir(const char *path) { return on_path(SOS_CALL_RMDIR, path, 0, 0); }
int mkdir(char *path, int mode) { return on_path(SOS_CALL_MKDIR, path, mode, 0); }
int chmod(char *path, int mode) { return on_path(SOS_CALL_CHMOD, path, mode, 0); }
int access(char *path, int how) { return on_path(SOS_CALL_ACCESS, path, how, 0); }

ssize_t read(int fd, void *to, size_t n) {
    return result(on_file(SOS_CALL_READ, fd, (int)to, (int)n, 0));
}

// All of it: a call moves 4096 bytes at most, and callers seldom expect a short write.
ssize_t write(int fd, const void *from, size_t n) {
    size_t done = 0;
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

off64_t lseek64(int fd, off64_t offset, int whence) {
    return result(on_file(SOS_CALL_LSEEK, fd, (int)&offset, whence, 0)) < 0 ? -1 : offset;
}

long lseek(int fd, long offset, int whence) {
    off64_t at = lseek64(fd, offset, whence);
    if (at > LONG_MAX) {
        errno = EOVERFLOW_;
        return -1;
    }
    return (long)at;
}

static int stat_done(int r, const sos_stat_t *from, struct stat *to) {
    if (result(r) < 0)
        return -1;
    if (from->size > LONG_MAX) {
        errno = EOVERFLOW_;
        return -1;
    }
    memset(to, 0, sizeof *to);
    to->st_ino = from->ino;
    to->st_mode = (mode_t)from->mode;
    to->st_nlink = 1;
    to->st_uid = (uid_t)from->uid;
    to->st_gid = (gid_t)from->gid;
    to->st_size = (unsigned long)from->size;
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
    if (fd >= 0 && fd < 3) {            // the terminal, or a pipe
        memset(to, 0, sizeof *to);
        to->st_mode = isatty(fd) ? S_IFCHR | 0600 : S_IFIFO | 0600;
        return 0;
    }
    sos_stat_t s = {0};
    return stat_done(on_file(SOS_CALL_FSTAT, fd, (int)&s, sizeof s, 0), &s, to);
}

// Only what the library's fdopen() asks: whether the file is open.
int fcntl(int fd, int what, ...) {
    struct stat st;
    return what == F_GETFL ? fstat(fd, &st) : result(-EINVAL);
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

// A file's mode, or -1. stat() refuses a file of 2 GiB and more, which can be removed and named all the same.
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

// The library's own files reach the system through this: of what is linked, its rename().
int trigger_syscall(int number, const void *args) {
    if (number == sys_renameat2) {
        const rename_context *r = args;
        if (r->flags || r->olddirfd != AT_FDCWD || r->newdirfd != AT_FDCWD)
            return result(-EINVAL);
        return result(call(SOS_CALL_RENAME, (int)r->oldpath, (int)strlen(r->oldpath), (int)r->newpath,
                           (int)strlen(r->newpath)));
    }
    return result(-ENOSYS);
}

// --- directories ---

struct __dirent_dir {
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
    // The numbers of the kinds differ: SOS's are Linux's, the library's its own.
    dir->entry.d_type = e->kind == SOS_DT_DIR ? DT_DIR : e->kind == SOS_DT_REG ? DT_REG
                      : e->kind == SOS_DT_LNK ? DT_LNK : DT_UNKNOWN;
    dir->entry.d_reclen = sizeof dir->entry;
    strlcpy(dir->entry.d_name, (const char *)e + e->name_at, sizeof dir->entry.d_name);
    return &dir->entry;
}

int closedir(DIR *dir) {
    int r = result(call(SOS_CALL_CLOSEDIR, dir->number, 0, 0, 0));
    free(dir);
    return r;
}

// --- time ---

int gettimeofday(struct timeval *tv, struct timezone *tz) {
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

int nanosleep(struct timespec *want, struct timespec *left) {
    if (want->tv_sec < 0 || want->tv_nsec < 0 || want->tv_nsec > 999999999)
        return result(-EINVAL);
    pause_us((uint64_t)want->tv_sec * 1000000 + (uint32_t)(want->tv_nsec + 999) / 1000);
    if (left)
        left->tv_sec = left->tv_nsec = 0;
    return 0;
}

int usleep(int us) {
    pause_us(us > 0 ? (uint64_t)us : 0);
    return 0;
}

int sleep(int s) {
    pause_us(s > 0 ? (uint64_t)s * 1000000 : 0);
    return 0;
}

// --- memory ---

void *sbrk(intptr_t more) {
    static char *at, *end;
    if (!at) {
        uint32_t room[2];
        if (call(SOS_CALL_HEAP, (int)room, 0, 0, 0) < 0) {
            errno = ENOMEM;
            return (void *)-1;
        }
        at = (char *)((room[0] + 7) & ~7u);
        end = (char *)room[1];
    }
    if (more > end - at || more < 0) {
        errno = ENOMEM;
        return (void *)-1;
    }
    char *was = at;
    at += more;
    return was;
}

// --- the start and the end ---

__attribute__((noreturn)) void _exit(int status) {
    for (;;)
        call(SOS_CALL_EXIT, status, 0, 0, 0);
}

__attribute__((noreturn)) void exit(int status) { __libc_finalize_and_exit(status); }

__attribute__((noreturn)) void abort(void) { _exit(134); }       // what a shell shows for SIGABRT elsewhere

// A counter of the compiler's own tests, weak and visible in its runtime library: ours, hidden, takes its
// place, or the program file would have a name in it.
volatile int chk_calls;

// The compiler puts checks around copies whose room it knows (sys/_fortify.h); one that fails ends here.
__attribute__((noreturn)) void __chk_fail(void) {
    static const char said[] = "a copy larger than its room: stopped\n";
    call(SOS_CALL_WRITE, 2, (int)said, sizeof said - 1, 0);
    abort();
}

#ifdef SOS_ELF
// Constructors and destructors (C has none, but __attribute__((constructor)) makes them): the linker's lists of
// them, in their order. The destructors run after everything atexit() was given, as they are given to it first.
typedef void start_fn(int argc, char **argv, char **envp);
extern start_fn *__preinit_array_start[], *__preinit_array_end[], *__init_array_start[], *__init_array_end[];
extern void (*__fini_array_start[])(void), (*__fini_array_end[])(void);

static void end_all(void) {
    for (unsigned i = (unsigned)(__fini_array_end - __fini_array_start); i--;)
        __fini_array_start[i]();
}

static void begin_all(int argc, char **argv, char **envp) {
    if (__fini_array_end != __fini_array_start)
        atexit(end_all);
    for (unsigned i = 0; i < (unsigned)(__preinit_array_end - __preinit_array_start); i++)
        __preinit_array_start[i](argc, argv, envp);
    for (unsigned i = 0; i < (unsigned)(__init_array_end - __init_array_start); i++)
        __init_array_start[i](argc, argv, envp);
}
#endif

void _start(int argc, char **argv, char **envp) {
    environ = envp;
    started_at = since_start();
#ifdef SOS_ELF
    begin_all(argc, argv, envp);
#endif
    exit(main(argc, argv, envp));
}
