// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory listing for sshd_tcp_record --check, apart from its other file: that one saw the
// FatFs stub's DIR, which <dirent.h>'s would clash with (the split stays).

#include <dirent.h>
#include <stdio.h>

#include "listdir.h"

int list_dir(const char *dir, void (*each)(const char *name, void *ctx), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) {
        perror(dir);
        return -1;
    }
    struct dirent *e;
    while ((e = readdir(d)))
        each(e->d_name, ctx);
    closedir(d);
    return 0;
}
