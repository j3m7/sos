// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A file's date and an open file's mode: utimensat(), futimens(), fchmod(). SOS keeps no time of the last access, so
// the first of the two times is only looked at. Only the file's owner and root may set a date, to now too, and an open file has to be
// open to write (EACCES). A date is from 1970 to 2038 (EINVAL), which are the card's.
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "files/openfiles_abi.h"

__attribute__((visibility("hidden"))) int __on_file(int number, int fd, int b, int c, int d);
__attribute__((visibility("hidden"))) int __set_date(const char *path, uint32_t sec, uint32_t nsec);

static int wrong(const struct timespec *t) {
    return t->tv_nsec != UTIME_NOW && t->tv_nsec != UTIME_OMIT && (t->tv_nsec < 0 || t->tv_nsec > 999999999);
}

// The date as SOS takes it. -1: it can't be one, errno.
static int date(const struct timespec t[2], uint32_t *sec, uint32_t *nsec) {
    *sec = 0, *nsec = SOS_UTIME_NOW;
    if (!t)
        return 0;
    if (wrong(&t[0]) || wrong(&t[1]) || (t[1].tv_nsec >= 0 && t[1].tv_nsec <= 999999999 && (t[1].tv_sec < 0 || t[1].tv_sec > UINT32_MAX))) {
        errno = EINVAL;
        return -1;
    }
    *sec = (uint32_t)t[1].tv_sec;
    *nsec = t[1].tv_nsec == UTIME_OMIT ? SOS_UTIME_OMIT : t[1].tv_nsec == UTIME_NOW ? SOS_UTIME_NOW : (uint32_t)t[1].tv_nsec;
    return 0;
}

int utimensat(int dir, const char *path, const struct timespec t[2], int flags) {
    uint32_t sec, nsec;
    if (flags & ~AT_SYMLINK_NOFOLLOW)           // there are no links to follow
        return errno = EINVAL, -1;
    if (dir != AT_FDCWD && *path != '/')
        return errno = ENOSYS, -1;
    if (date(t, &sec, &nsec) < 0)
        return -1;
    return nsec == SOS_UTIME_OMIT ? access(path, F_OK) : __set_date(path, sec, nsec);
}

int futimens(int fd, const struct timespec t[2]) {
    uint32_t sec, nsec;
    if (date(t, &sec, &nsec) < 0)
        return -1;
    return nsec == SOS_UTIME_OMIT ? (fcntl(fd, F_GETFD) < 0 ? -1 : 0) : __on_file(SOS_CALL_FSETATTR, fd, (int)SOS_MODE_KEEP, (int)sec, (int)nsec);
}

int fchmod(int fd, mode_t mode) { return __on_file(SOS_CALL_FSETATTR, fd, (int)(mode & 07777), 0, (int)SOS_UTIME_OMIT); }
