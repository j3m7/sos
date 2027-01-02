// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The programs tar and unzip on the PC: each is a module of its own (apps/tar and the firmware's sources as a program has them),
// loaded anew for every run, as SOS does. Its calls are served by the firmware's files/openfiles.c over the card of the test. What
// stands between the two on a board (native/run_call.c, native/run_host.c) has tests of its own; here sos() takes its place.

#include "tar_program.h"

#include <dlfcn.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/files.h"
#include "files/openfiles.h"
#include "files/openfiles_abi.h"
#include "files/rm.h"
#include "native/abi.h"
#include "net/progconn_abi.h"

unsigned tar_program_calls, tar_program_lines;
bool (*tar_program_before)(int number, const char *path);
bool tar_program_terminal, tar_program_write_fails, tar_program_cut;

// The program's random numbers, for the tests the predictable ones (stubs/pico/rand.h).
#define get_rand_64 stub_rand_64
#include "pico/rand.h"
#undef get_rand_64
__attribute__((visibility("default"))) uint64_t get_rand_64(void);
uint64_t get_rand_64(void) { return stub_rand_64(); }

#if defined(__SANITIZE_ADDRESS__)       // a program that is stopped gives nothing back: on a board its memory goes whole
#include <sanitizer/lsan_interface.h>
#define LEAKS(on) ((on) ? __lsan_enable() : __lsan_disable())
#else
#define LEAKS(on) ((void)0)
#endif

static openfiles_t files;
static openfiles_paths_t paths;
static openfiles_mark_path_t marks[OPENFILES_MARKS];
static shell_t *shell;
static jmp_buf over;
static int exit_status;                 // of a program that ends itself; -1: it was stopped

__attribute__((visibility("default"))) int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d);

static int32_t serve(int number, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, const void *in, size_t n, const void *in2, size_t n2,
                     void *to) {
    static _Alignas(8) uint8_t data[SOS_IO_MAX];
    if (n + n2 > sizeof data)
        return -SOS_EINVAL;
    if (n)
        memcpy(data, in, n);
    if (n2)
        memcpy(data + n, in2, n2);
    openfiles_req_t req = { (uint32_t)number, { a0, a1, a2, a3 }, (uint32_t)(n + n2) };
    openfiles_ans_t ans;
    while (!openfiles_serve(&files, &req, data, &ans)) {}
    if (to && ans.len)
        memcpy(to, data, ans.len);
    return ans.value;
}

int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    const char *path = (const char *)a;
    bool by_path = number == SOS_CALL_OPEN || (number >= SOS_CALL_STAT && number <= SOS_CALL_CHMOD) || number == SOS_CALL_UTIMENS ||
                   (number >= SOS_CALL_KEEP && number <= SOS_CALL_OPENDIR) || number == SOS_CALL_MKDIR_STAT ||
                   number == SOS_CALL_UNLINK_IF || number == SOS_CALL_TAKE_PERM;
    tar_program_calls++;
    if (tar_program_before) {
        char name[SOS_PATH_LONG + 1] = "";
        if (by_path && b < sizeof name)
            memcpy(name, path, b);
        if (tar_program_before(number, name))
            longjmp(over, 1);
    }
    switch (number) {
    case SOS_CALL_EXIT:
        exit_status = (int)a;
        longjmp(over, 1);
    case SOS_CALL_READ:
        if (!a) {
            int n;
            do                              // a read waits for the other command
                n = shell_read_in(shell, (void *)b, c < SOS_IO_MAX ? c : SOS_IO_MAX);
            while (!n);
            return n > 0 ? n : n == SHELL_IN_END ? 0 : -SOS_EIO;
        }
        return serve(number, (uint32_t)a, (uint32_t)(c < SOS_IO_MAX ? c : SOS_IO_MAX), 0, 0, NULL, 0, NULL, 0, (void *)b);
    case SOS_CALL_WRITE: {
        size_t n = c < SOS_IO_MAX ? c : SOS_IO_MAX;
        if (a == 1 && tar_program_write_fails)
            return -SOS_EIO;
        if (a == 1)
            shell_write(shell, (const char *)b, n);
        else if (a == 2)
            shell_ewrite(shell, (const char *)b, n);
        else
            return serve(number, (uint32_t)a, 0, 0, 0, (const void *)b, n, NULL, 0, NULL);
        return (int)n;
    }
    case SOS_CALL_LSEEK:
        return serve(number, (uint32_t)a, (uint32_t)c, (uint32_t)*(int64_t *)b, (uint32_t)(*(int64_t *)b >> 32), NULL, 0, NULL, 0, (void *)b);
    case SOS_CALL_FSTAT:
    case SOS_CALL_READDIR:
        return serve(number, (uint32_t)a, (uint32_t)c, 0, 0, NULL, 0, NULL, 0, (void *)b);
    case SOS_CALL_CLOSE:
    case SOS_CALL_FSYNC:
    case SOS_CALL_CLOSEDIR:
    case SOS_CALL_FSETATTR:
        return serve(number, (uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)d, NULL, 0, NULL, 0, NULL);
    case SOS_CALL_OPEN:
    case SOS_CALL_UNLINK:
    case SOS_CALL_RMDIR:
    case SOS_CALL_CHMOD:
    case SOS_CALL_KEEP:
    case SOS_CALL_TAKE_PERM:
    case SOS_CALL_OPENDIR:
        return serve(number, (uint32_t)c, (uint32_t)d, 0, 0, path, b, NULL, 0, NULL);
    case SOS_CALL_STAT:
        return serve(number, (uint32_t)d, 0, 0, 0, path, b, NULL, 0, (void *)c);
    case SOS_CALL_MKDIR_STAT:
        return serve(number, (uint32_t)c & 0xffff, (uint32_t)c >> 16, 0, 0, path, b, NULL, 0, (void *)d);
    case SOS_CALL_SETATTR_IF:
    case SOS_CALL_UNLINK_IF:
        return serve(number, (uint32_t)b, 0, 0, 0, path, b, (const void *)c, d, NULL);
    case SOS_CALL_RENAME_AS:
        return serve(number, (uint32_t)b, (uint32_t)d & ~0xffffu, 0, 0, path, b, (const void *)c, (d & 0xffff) + (uint32_t)d / (1u << 24), NULL);
    case SOS_CALL_ISATTY:
        return a == 0 ? !shell_input_piped(shell) && tar_program_terminal : a == 1 && !shell_output_piped(shell);
    case SOS_CALL_POLL:                 // one, the input (net/progconn.c)
        if (((sos_poll_t *)a)->handle != SOS_POLL_INPUT || b != 1)
            abort();
        return shell_input_piped(shell) ? 0 : -SOS_EBADF;
    case SOS_CALL_RANDOM:
        for (size_t i = 0; i < b; i++)
            ((uint8_t *)a)[i] = (uint8_t)stub_rand_64();
        return (int)b;
    case SOS_CALL_GETCWD:
        snprintf((char *)a, b, "%s", shell->cwd);
        return (int)strlen(shell->cwd) + 1;
    case SOS_CALL_CLOCK:
    case SOS_CALL_TIME:
        *(int64_t *)a = (int64_t)time_us_64();
        return 0;
    case SOS_CALL_OUTPUT_CUT:
        tar_program_cut = true;
        return 0;
    case SOS_CALL_PROGRESS:
        tar_program_lines += tar_program_terminal && b;
        return tar_program_terminal ? 250 : -SOS_ENOTTY;
    default:
        fprintf(stderr, "tar_program: call %d\n", number);
        abort();
    }
}

static bool works_in(void *of, const char *path) {      // native/run_host.c, somebody_works_in()
    const char *who;
    const fs_cred_t *cred = ((const openfiles_t *)of)->who;
    return rm_cwd_within(cred, path, shell->cwd) || rm_cwd_used_by_others(cred, path, &who) != NULL;
}

int tar_program_run(const char *module, shell_t *sh, int argc, char **argv) {
    void *of = dlopen(module, RTLD_NOW | RTLD_LOCAL);
    int (*start)(int, char **) = NULL;
    if (of)
        *(void **)&start = dlsym(of, "program_main");
    if (!start) {
        fprintf(stderr, "%s\n", dlerror());
        abort();
    }
    shell = sh;
    tar_program_calls = 0;
    tar_program_cut = false;
    if (!openfiles_begin(&files, &paths, files_cred(sh), sh->cwd))
        abort();
    files.mark_paths = marks;
    files.busy = works_in;
    files.changes_of = &files;
    volatile int status = exit_status = -1;
    LEAKS(false);
    if (!setjmp(over))
        status = start(argc, argv);
    else
        status = exit_status;
    LEAKS(true);
    fs_err_t err;
    while (openfiles_close_one(&files, &err)) {}
    dlclose(of);
    return status;
}
