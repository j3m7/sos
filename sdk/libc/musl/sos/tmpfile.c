// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tmpfile() and tmpnam(), in place of musl's: SOS has no /tmp, but a directory for each user, /var/tmp/<uid>, which nobody else
// can look into. What an interrupted program leaves there goes when the card is mounted next (docs/design/permissions.md §5).

#include "stdio_impl.h"
#include "syscall.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define TRIES 100
hidden char *__randname(char *);

// A path in it that wasn't there a moment ago. The uid is that of the user's home, as no call says it.
static int new_path(char to[L_tmpnam]) {
    static const char top[] = "/var/tmp/";
    _Static_assert(sizeof top - 1 + sizeof "65535/" - 1 + 4 + 1 <= L_tmpnam, "the longest path has room");
    const char *home = getenv("HOME");
    struct stat st;
    char digits[5], name[6];
    int n = 0;
    if (!home) {
        errno = ENOENT;
        return -1;
    }
    if (stat(home, &st))
        return -1;
    unsigned uid = st.st_uid & 0xffff;
    do
        digits[n++] = (char)('0' + uid % 10);
    while (uid /= 10);
    char *p = to + sizeof top - 1;
    memcpy(to, top, sizeof top - 1);
    while (n)
        *p++ = digits[--n];
    *p++ = '/';
    __randname(name);
    memcpy(p, name, 4);
    p[4] = 0;
    return 0;
}

FILE *tmpfile(void) {
    char path[L_tmpnam];
    for (int i = 0; i < TRIES; i++) {
        if (new_path(path))
            return NULL;
        int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 && errno == EEXIST)
            continue;
        if (fd < 0)
            return NULL;
        FILE *f = __gone_at_close(path) ? __fdopen(fd, "w+") : NULL;    // SOS removes no open file: close() or _exit() does it
        if (!f) {
            close(fd);
            unlink(path);               // it is still there only if there was no memory to note it
            errno = ENOMEM;
        }
        return f;
    }
    return NULL;
}

char *tmpnam(char *to) {
    static char own[L_tmpnam];
    char path[L_tmpnam];
    for (int i = 0; i < TRIES; i++) {
        if (new_path(path))
            return NULL;
        if (access(path, F_OK) && errno == ENOENT)
            return strcpy(to ? to : own, path);
    }
    return NULL;
}
