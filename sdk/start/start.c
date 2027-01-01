// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The startup code, as small as it can be: the firmware enters _start with argc, argv and the
// environment in r0 to r2, and in r9 where a program in two parts finds its data (0 for one in one part). The calls are those of
// native/abi.h, one function each until there is a C library: an answer below 0 is an error's number, negated.

#include "native/abi.h"
#include "sos.h"

int main(int argc, char **argv, char **envp);

static int call(int number, int a, int b, int c, int d) {
    register int r0 __asm__("r0") = a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r3 __asm__("r3") = d;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return r0;
}

static int length(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

int sos_call(int number, int a, int b, int c, int d) { return call(number, a, b, c, d); }
int open(const char *path, int flags, int mode) { return call(SOS_CALL_OPEN, (int)path, length(path), flags, mode); }
int close(int file) { return call(SOS_CALL_CLOSE, file, 0, 0, 0); }
int read(int file, void *to, unsigned bytes) { return call(SOS_CALL_READ, file, (int)to, (int)bytes, 0); }
int write(int file, const void *from, unsigned bytes) { return call(SOS_CALL_WRITE, file, (int)from, (int)bytes, 0); }
int seek(int file, long long *offset, int whence) { return call(SOS_CALL_LSEEK, file, (int)offset, whence, 0); }
int unlink(const char *path) { return call(SOS_CALL_UNLINK, (int)path, length(path), 0, 0); }
int mkdir(const char *path, int mode) { return call(SOS_CALL_MKDIR, (int)path, length(path), mode, 0); }
int rmdir(const char *path) { return call(SOS_CALL_RMDIR, (int)path, length(path), 0, 0); }
int opendir(const char *path) { return call(SOS_CALL_OPENDIR, (int)path, length(path), 0, 0); }
int closedir(int dir) { return call(SOS_CALL_CLOSEDIR, dir, 0, 0, 0); }
int stat(const char *path, sos_stat_t *to) {
    return call(SOS_CALL_STAT, (int)path, length(path), (int)to, sizeof *to);
}
int rename(const char *from, const char *to) {
    return call(SOS_CALL_RENAME, (int)from, length(from), (int)to, length(to));
}

int isatty(int file) { return call(SOS_CALL_ISATTY, file, 0, 0, 0); }
int getcwd(char *to, unsigned bytes) { return call(SOS_CALL_GETCWD, (int)to, (int)bytes, 0, 0); }
int now(long long *us) { return call(SOS_CALL_TIME, (int)us, 0, 0, 0); }
int clock_us(long long *us) { return call(SOS_CALL_CLOCK, (int)us, 0, 0, 0); }
int sleep_us(unsigned long long us) { return call(SOS_CALL_SLEEP, (int)us, (int)(us >> 32), 0, 0); }

void _exit(int status) {
    for (;;)
        call(SOS_CALL_EXIT, status, 0, 0, 0);
}

// In our compiler's run time library, for the routines that compute doubles: only in programs that have those.
extern void __thumb_has(unsigned what) __attribute__((weak));

void _start(int argc, char **argv, char **envp, unsigned has) {
#ifdef SOS_NO_DCP                          // -mno-dcp: neither the program nor the library learns of the coprocessor
    has &= ~1u;
#endif
    if (__thumb_has)
        __thumb_has(has);
    _exit(main(argc, argv, envp));
}
