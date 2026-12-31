// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What musl's stdio asks of the kernel (musl/private/syscall.h), on this library's own calls (sos.c). Apart from sos.c, so that
// a program without stdio has none of it.

#include "stdio_impl.h"
#include "syscall.h"

#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

long __sos_result(long r) {
    if (r >= 0)
        return r;
    errno = (int)-r;
    return -1;
}

static long answer(long r) { return r < 0 ? -errno : r; }

// Before a person is asked for a line, they see what was printed without a line's end, a prompt: so it is with glibc, but
// not with musl.
long __sos_SYS_read(int fd, void *to, size_t n) {
    FILE *out = __stdout_used;
    if (fd == 0 && out && out->wpos != out->wbase && out->lbf >= 0 && isatty(0))
        fflush(out);
    return answer(read(fd, to, n));
}

// Two places: the rest of what the caller wants, then the stream's buffer. One call to SOS, as a second one could wait for a
// key when all there was has been read. When the buffer is the larger one it goes through that.
long __sos_SYS_readv(int fd, const struct iovec *v, int n) {
    if (n != 2 || v[0].iov_len >= v[1].iov_len)
        return __sos_SYS_read(fd, v[0].iov_base, v[0].iov_len);
    char *buf = v[1].iov_base;
    size_t first = v[0].iov_len;
    long got = __sos_SYS_read(fd, buf, v[1].iov_len);
    if (got <= 0)
        return got;
    if ((size_t)got <= first) {
        memcpy(v[0].iov_base, buf, (size_t)got);
        return got;
    }
    memcpy(v[0].iov_base, buf, first);
    memmove(buf, buf + first, (size_t)got - first);
    return got;
}

long __sos_SYS_writev(int fd, const struct iovec *v, int n) {
    long done = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i].iov_len)
            continue;
        long r = answer(write(fd, v[i].iov_base, v[i].iov_len));
        if (r < 0)
            return done ? done : r;
        done += r;
        if ((size_t)r < v[i].iov_len)
            break;
    }
    return done;
}

long __sos_SYS_close(int fd) { return answer(close(fd)); }

// Asked for a terminal's size, only to learn whether it is one.
long __sos_SYS_ioctl(int fd, int what, void *to) {
    (void)to;
    return what == TIOCGWINSZ && isatty(fd) ? 0 : -ENOTTY;
}

long __sos_SYS_unlink(const char *path) { return answer(unlink(path)); }

// There are no links to read: EINVAL when something is there, as for any file that isn't one.
long __sos_SYS_readlink(const char *path, char *to, size_t n) {
    (void)to, (void)n;
    return access(path, F_OK) < 0 ? -errno : -EINVAL;
}

// No program starts another.
FILE *popen(const char *command, const char *mode) {
    (void)command, (void)mode;
    errno = ENOSYS;
    return NULL;
}

int pclose(FILE *f) {
    (void)f;
    errno = ECHILD;
    return -1;
}
