// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card (see store.h).

#include "mail/store.h"

#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"

_Static_assert(sizeof(MAIL_ACCTS_DIR) - 1 + 1 + MAIL_NAME_MAX + 4 < 48, "paths fit");

static void account_path(char out[48], const char *name, const char *suffix) {
    snprintf(out, 48, "%s/%s%s", MAIL_ACCTS_DIR, name, suffix);
}

static char text[MAIL_ACCOUNT_FILE_MAX + 1];    // one account file at a time (the main loop)

const char *mail_store_load(const char *name, mail_account_t *a) {
    memset(a, 0, sizeof(*a));
    if (!mail_name_ok(name))
        return "an account name is 1-16 of a-z, 0-9 and '-'";
    if (!sdcard_mount(NULL))
        return "no SD card";
    char path[48];
    account_path(path, name, "");
    FIL f;
    FRESULT fr = f_open(&f, path, FA_READ);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
        return "no such account";
    if (fr != FR_OK)
        return files_error(fr);
    UINT got = 0;
    fr = f_read(&f, text, sizeof(text), &got);
    f_close(&f);
    if (fr != FR_OK)
        return files_error(fr);
    const char *err = got > MAIL_ACCOUNT_FILE_MAX ? "larger than an account file"
                                                  : mail_account_parse(name, text, got, a);
    memset(text, 0, sizeof(text));
    return err;
}

bool mail_store_exists(const char *name) {
    char path[48];
    FILINFO fi;
    account_path(path, name, "");
    return mail_name_ok(name) && sdcard_mount(NULL) && f_stat(path, &fi) == FR_OK;
}

static const char *make_dir(const char *path) {
    FRESULT fr = (FRESULT)files_make_dirs(path, true);
    return fr == FR_OK ? NULL : files_error(fr);
}

const char *mail_store_add(const mail_account_t *a) {
    size_t n = mail_account_format(a, text, sizeof(text));
    if (n == 0)
        return "the account isn't complete";
    const char *err = NULL;
    char path[48], tmp[48];
    account_path(path, a->name, "");
    account_path(tmp, a->name, ".new");
    if (!sdcard_mount(NULL))
        err = "no SD card";
    else if (mail_store_exists(a->name))
        err = "the account exists (mail remove it first)";
    else if ((err = make_dir(MAIL_ACCTS_DIR)) == NULL) {
        f_unlink(tmp);                          // a cut write's leftover
        FIL f;
        FRESULT fr = f_open(&f, tmp, FA_WRITE | FA_CREATE_NEW);
        UINT wrote = 0;
        if (fr == FR_OK) {
            fr = f_write(&f, text, (UINT)n, &wrote);
            FRESULT fc = f_close(&f);
            if (fr == FR_OK)
                fr = fc;
            if (fr == FR_OK && wrote != n)
                fr = FR_DENIED;                 // card full
            if (fr == FR_OK)
                fr = f_rename(tmp, path);
            if (fr != FR_OK)
                f_unlink(tmp);
        }
        if (fr != FR_OK)
            err = wrote != n && fr == FR_DENIED ? "the card is full" : files_error(fr);
    }
    memset(text, 0, sizeof(text));
    return err;
}

const char *mail_store_set_sent(const char *name, bool append, bool *changed) {
    *changed = false;
    static mail_account_t a;                // with the sealed secret: wiped below
    const char *err = mail_store_load(name, &a);
    if (err == NULL && a.sent_append != append) {
        a.sent_append = append;
        size_t n = mail_account_format(&a, text, sizeof(text));
        char path[48];
        account_path(path, name, "");
        static stage_t st;                  // too big for the stack
        FRESULT fr = n == 0 ? FR_INVALID_PARAMETER : stage_open(&st, path);
        UINT wrote = 0;
        if (fr == FR_OK) {
            fr = f_write(&st.f, text, (UINT)n, &wrote);
            if (fr == FR_OK && wrote != n)
                fr = FR_DENIED;             // card full
            if (fr == FR_OK)
                fr = stage_commit(&st);
            else
                stage_abort(&st);
        }
        if (n == 0)
            err = "the account isn't complete";
        else if (fr != FR_OK)
            err = wrote != n && fr == FR_DENIED ? "the card is full" : files_error(fr);
        else
            *changed = true;
        memset(text, 0, sizeof(text));
    }
    memset(&a, 0, sizeof(a));
    return err;
}

const char *mail_store_remove(const char *name) {
    if (!mail_name_ok(name))
        return "an account name is 1-16 of a-z, 0-9 and '-'";
    if (!sdcard_mount(NULL))
        return "no SD card";
    char path[48];
    account_path(path, name, "");
    FRESULT fr = f_unlink(path);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
        return "no such account";
    return fr == FR_OK ? NULL : files_error(fr);
}

const char *mail_store_each(mail_store_fn fn, void *arg) {
    if (!sdcard_mount(NULL))
        return "no SD card";
    DIR d;
    FRESULT fr = f_opendir(&d, MAIL_ACCTS_DIR);
    if (fr == FR_NO_PATH || fr == FR_NO_FILE)
        return "";
    if (fr != FR_OK)
        return files_error(fr);
    FILINFO fi;
    unsigned seen = 0;
    while (seen < MAIL_ACCOUNTS_MAX && f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (fi.fattrib & AM_DIR)
            continue;
        mail_account_t a;
        if (!mail_name_ok(fi.fname)) {
            fn(fi.fname, NULL, "not an account name", arg);
        } else {
            const char *err = mail_store_load(fi.fname, &a);
            fn(fi.fname, err ? NULL : &a, err, arg);
        }
        memset(&a, 0, sizeof(a));
        seen++;
    }
    f_closedir(&d);
    return NULL;
}
