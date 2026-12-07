// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// No SD card, for host programs that link wolfSSH's SFTP server (src/ssh/sftp_wolf.c with
// src/ssh/sftp_fs.c and src/files/files.c, as the firmware does) but don't use the card: every
// FatFs call fails as if no card were in, and the shell output files.c may write goes nowhere.
// A program that serves files defines these itself instead (a card in memory).

#include <stdint.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/sdcard.h"
#include "shell/shell.h"

uint64_t time_us_64(void) { return 0; }

FSIZE_t test_f_size(const FIL *fp) { (void)fp; return 0; }
FRESULT f_open(FIL *fp, const char *path, BYTE mode) { (void)fp; (void)path; (void)mode; return FR_NOT_READY; }
FRESULT f_close(FIL *fp) { (void)fp; return FR_NOT_READY; }
FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) { (void)fp; (void)buf; (void)btr; *br = 0; return FR_NOT_READY; }
FRESULT f_write(FIL *fp, const void *buf, UINT btw, UINT *bw) { (void)fp; (void)buf; (void)btw; *bw = 0; return FR_NOT_READY; }
FRESULT f_sync(FIL *fp) { (void)fp; return FR_NOT_READY; }
FRESULT f_lseek(FIL *fp, FSIZE_t ofs) { (void)fp; (void)ofs; return FR_NOT_READY; }
FRESULT f_stat(const char *path, FILINFO *fno) { (void)path; (void)fno; return FR_NOT_READY; }
FRESULT f_opendir(DIR *dp, const char *path) { (void)dp; (void)path; return FR_NOT_READY; }
FRESULT f_readdir(DIR *dp, FILINFO *fno) { (void)dp; fno->fname[0] = '\0'; return FR_NOT_READY; }
FRESULT f_closedir(DIR *dp) { (void)dp; return FR_NOT_READY; }
FRESULT f_mkdir(const char *path) { (void)path; return FR_NOT_READY; }
FRESULT f_unlink(const char *path) { (void)path; return FR_NOT_READY; }
FRESULT f_rename(const char *path_old, const char *path_new) { (void)path_old; (void)path_new; return FR_NOT_READY; }
FRESULT f_truncate(FIL *fp) { (void)fp; return FR_NOT_READY; }
FRESULT f_utime(const char *path, const FILINFO *fno) { (void)path; (void)fno; return FR_NOT_READY; }
FRESULT f_chmod(const char *path, BYTE attr, BYTE mask) { (void)path; (void)attr; (void)mask; return FR_NOT_READY; }
FRESULT f_getcwd(char *buff, UINT len) { (void)buff; (void)len; return FR_NOT_READY; }
const char *FRESULT_str(FRESULT i) { (void)i; return "no card"; }

bool sdcard_mount(shell_t *sh) { (void)sh; return false; }
bool sdcard_mounted(void) { return false; }
uint32_t sdcard_generation(void) { return 1; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
void shell_hurry(shell_t *sh) { (void)sh; }   // the main loop's sleep (#1079): none here
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }
#include "../shell_pipe_stub.h"
