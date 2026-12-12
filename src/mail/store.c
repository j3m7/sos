// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card (see store.h).

#include "mail/store.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "ff.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs_fresult.h"

_Static_assert(sizeof(MAIL_ACCTS_DIR) - 1 + 1 + MAIL_NAME_MAX + 4 < 48, "paths fit");

static void account_path(char out[48], const char *name, const char *suffix) {
    snprintf(out, 48, "%s/%s%s", MAIL_ACCTS_DIR, name, suffix);
}

const char mail_store_oom[] = "out of memory";

// An account file's text (with the sealed secret): on the heap for one call, wiped when given back.
#define TEXT_SIZE (MAIL_ACCOUNT_FILE_MAX + 1)

static char *text_take(void) {
    // DMA target: f_read's buffer (psram.md §3.2); wiped (§3.3)
    return heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, TEXT_SIZE);
}

static void text_give(char *text) {
    if (text) {
        keyprov_wipe(text, TEXT_SIZE);
        heap_release(HEAP_MAIL, text);
    }
}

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
    char *text = text_take();
    if (!text) {
        f_close(&f);
        return mail_store_oom;
    }
    UINT got = 0;
    fr = f_read(&f, text, TEXT_SIZE, &got);
    f_close(&f);
    const char *err = fr != FR_OK                  ? files_error(fr)
                      : got > MAIL_ACCOUNT_FILE_MAX ? "larger than an account file"
                                                    : mail_account_parse(name, text, got, a);
    text_give(text);
    return err;
}

bool mail_store_exists(const char *name) {
    char path[48];
    FILINFO fi;
    account_path(path, name, "");
    return mail_name_ok(name) && sdcard_mount(NULL) && f_stat(path, &fi) == FR_OK;
}

// Only `mail add` writes an account, and only on the console (mail_cmd.c's mail_add()): this
// file has no shell to ask, so it names the console's cred itself.
static const char *make_dir(const char *path) {
    FRESULT fr = fs_name_to_fresult(files_make_dirs(&FS_CONSOLE, path, true));
    return fr == FR_OK ? NULL : files_error(fr);
}

const char *mail_store_add(const mail_account_t *a) {
    char *text = text_take();
    if (!text)
        return mail_store_oom;
    size_t n = mail_account_format(a, text, TEXT_SIZE);
    if (n == 0) {
        text_give(text);
        return "the account isn't complete";
    }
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
                fr = FILES_FULL;                // card full
            if (fr == FR_OK)
                fr = f_rename(tmp, path);
            if (fr != FR_OK)
                f_unlink(tmp);
        }
        if (fr != FR_OK)
            err = files_error(fr);
    }
    text_give(text);
    return err;
}

const char *mail_store_set_sent(const char *name, bool append, bool *changed) {
    *changed = false;
    // A DMA target: embeds a FIL (psram.md §3.2); wiped (§3.3).
    struct {
        mail_account_t a;                   // with the sealed secret: wiped below
        stage_t st;                         // its file's buffer, the account's text: the same
    } *w = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*w));
    if (!w)
        return mail_store_oom;
    char *text = NULL;                      // taken after the load: one text block at a time
    const char *err = mail_store_load(name, &w->a);
    if (err == NULL && w->a.sent_append != append && !(text = text_take()))
        err = mail_store_oom;
    if (err == NULL && w->a.sent_append != append) {
        w->a.sent_append = append;
        size_t n = mail_account_format(&w->a, text, TEXT_SIZE);
        char path[48];
        account_path(path, name, "");
        // mail sent: the console's alone (mail_cmd.c), and /var/conf is its.
        FRESULT fr = n == 0 ? FR_INVALID_PARAMETER : stage_open(&w->st, &FS_CONSOLE, path);
        size_t wrote = 0;
        if (fr == FR_OK) {
            fr = fs_to_fresult(fs_write(&w->st.f, text, n, &wrote));
            if (fr == FR_OK && wrote != n)
                fr = FILES_FULL;            // card full
            if (fr == FR_OK)
                fr = stage_commit(&w->st);
            else
                stage_abort(&w->st);
        }
        if (n == 0)
            err = "the account isn't complete";
        else if (fr != FR_OK)
            err = files_error(fr);
        else
            *changed = true;
    }
    text_give(text);
    keyprov_wipe(w, sizeof(*w));
    heap_release(HEAP_MAIL, w);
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
