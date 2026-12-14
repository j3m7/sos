// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card (see store.h), through the file layer (src/fs). They are the
// console's settings, in the protected /var/conf. Writes come only from console-only commands
// (`mail add`, `mail remove`, `mail sent`: mail_cmd.c refuses them elsewhere) and go as the shell
// that asked (`who`, its files_cred(): FS_CONSOLE). Reads are SOS's own, of its settings for the
// mail service, whichever shell's or job's mail needs them (send, sync, check, list), so they go
// as FS_SYSTEM, as tls reads its roots. Results are worded as FatFs's were (fs/fs_fresult.h), so
// the words stay.

#include "mail/store.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_fresult.h"

_Static_assert(sizeof(MAIL_ACCTS_DIR) - 1 + 1 + MAIL_NAME_MAX + 4 < 48, "paths fit");

static void account_path(char out[48], const char *name, const char *suffix) {
    snprintf(out, 48, "%s/%s%s", MAIL_ACCTS_DIR, name, suffix);
}

const char mail_store_oom[] = "out of memory";

// An account file's text (with the sealed secret): on the heap for one call, wiped when given back.
#define TEXT_SIZE (MAIL_ACCOUNT_FILE_MAX + 1)

static char *text_take(void) {
    // DMA target: fs_read's buffer (psram.md §3.2); wiped (§3.3)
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
    fs_file_t f;                            // where the FIL was
    FRESULT fr = fs_to_fresult(fs_open(&f, &FS_SYSTEM, path, FS_O_READ));
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
        return "no such account";
    if (fr != FR_OK)
        return files_error(fr);
    char *text = text_take();
    if (!text) {
        fs_close(&f);
        return mail_store_oom;
    }
    size_t got = 0;
    fr = fs_to_fresult(fs_read(&f, text, TEXT_SIZE, &got));
    fs_close(&f);
    const char *err = fr != FR_OK                  ? files_error(fr)
                      : got > MAIL_ACCOUNT_FILE_MAX ? "larger than an account file"
                                                    : mail_account_parse(name, text, got, a);
    text_give(text);
    return err;
}

// Whether something is at `path`. The fs_stat_t (288 bytes) is this frame's alone, not its
// callers' (mail_store_add() goes on to write).
static __attribute__((noinline)) bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

bool mail_store_exists(const char *name) {
    char path[48];
    account_path(path, name, "");
    return mail_name_ok(name) && sdcard_mount(NULL) && there(path);
}

// Only `mail add` writes an account, and only on the console (mail_cmd.c's mail_add()).
static const char *make_dir(const fs_cred_t *who, const char *path) {
    FRESULT fr = fs_name_to_fresult(files_make_dirs(who, path, true));
    return fr == FR_OK ? NULL : files_error(fr);
}

const char *mail_store_add(const fs_cred_t *who, const mail_account_t *a) {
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
    else if ((err = make_dir(who, MAIL_ACCTS_DIR)) == NULL) {
        fs_remove(who, tmp);                    // a cut write's leftover
        fs_file_t f;                            // where the FIL was
        FRESULT fr = fs_name_to_fresult(
            fs_open(&f, who, tmp, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL));
        size_t wrote = 0;
        if (fr == FR_OK) {
            fr = fs_to_fresult(fs_write(&f, text, n, &wrote));  // short: FILES_FULL, card full
            FRESULT fc = fs_to_fresult(fs_close(&f));
            if (fr == FR_OK)
                fr = fc;
            if (fr == FR_OK && wrote != n)
                fr = FILES_FULL;                // card full
            if (fr == FR_OK)
                fr = fs_name_to_fresult(fs_rename(who, tmp, path, 0));
            if (fr != FR_OK)
                fs_remove(who, tmp);
        }
        if (fr != FR_OK)
            err = files_error(fr);
    }
    text_give(text);
    return err;
}

const char *mail_store_set_sent(const fs_cred_t *who, const char *name, bool append,
                                bool *changed) {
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
        FRESULT fr = n == 0 ? FR_INVALID_PARAMETER : stage_open(&w->st, who, path);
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

const char *mail_store_remove(const fs_cred_t *who, const char *name) {
    if (!mail_name_ok(name))
        return "an account name is 1-16 of a-z, 0-9 and '-'";
    if (!sdcard_mount(NULL))
        return "no SD card";
    char path[48];
    account_path(path, name, "");
    FRESULT fr = fs_name_to_fresult(fs_remove(who, path));
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
        return "no such account";
    return fr == FR_OK ? NULL : files_error(fr);
}

const char *mail_store_each(mail_store_fn fn, void *arg) {
    if (!sdcard_mount(NULL))
        return "no SD card";
    fs_dir_t d;                             // where the DIR was
    FRESULT fr = fs_to_fresult(fs_opendir(&d, &FS_SYSTEM, MAIL_ACCTS_DIR));
    if (fr == FR_NO_PATH || fr == FR_NO_FILE)
        return "";
    if (fr != FR_OK)
        return files_error(fr);
    fs_stat_t st;                           // where the FILINFO was
    unsigned seen = 0;
    while (seen < MAIL_ACCOUNTS_MAX && fs_readdir(&d, &st) == FS_OK && st.name[0]) {
        if (st.kind == FS_KIND_DIR)
            continue;
        mail_account_t a;
        if (!mail_name_ok(st.name)) {
            fn(st.name, NULL, "not an account name", arg);
        } else {
            const char *err = mail_store_load(st.name, &a);
            fn(st.name, err ? NULL : &a, err, arg);
        }
        memset(&a, 0, sizeof(a));
        seen++;
    }
    fs_closedir(&d);
    return NULL;
}
