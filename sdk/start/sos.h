// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What start.c gives a program. These aren't the C library's: no errno, and nothing is buffered.

#ifndef SOS_H
#define SOS_H

#include "native/abi.h"

int open(const char *path, int flags, int mode);
int close(int file);
int read(int file, void *to, unsigned bytes);           // at most 4096 at once
int write(int file, const void *from, unsigned bytes);
int seek(int file, long long *offset, int whence);      // the new offset in *offset
int stat(const char *path, sos_stat_t *to);
int unlink(const char *path);
int rename(const char *from, const char *to);
int mkdir(const char *path, int mode);
int rmdir(const char *path);
int opendir(const char *path);
int closedir(int dir);
int isatty(int file);
int getcwd(char *to, unsigned bytes);                   // the path's bytes with its zero
int now(long long *us);                                 // since 1970
int clock_us(long long *us);                            // since the board's start
int sleep_us(unsigned long long us);
int sos_call(int number, int a, int b, int c, int d);   // any call as it is
void _exit(int status);

#endif
