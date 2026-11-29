// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mail list` and `mail read` (see mail_read.h).

#include "mail/mail_read.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "core/heaptag.h"
#include "core/settings.h"
#include "ff.h"
#include "files/sdcard.h"
#include "mail/account.h"
#include "mail/folder.h"
#include "mail/header.h"
#include "mail/maildir.h"
#include "mail/mutf7.h"
#include "mail/state.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "shell/termtext.h"
#include "time/timeconv.h"
#include "time/tzrule.h"
#if SOS_HAVE_PAGER
#include "edit/edit.h"
#endif

#define HEADER_READ 2048                // bytes of a message read for its header fields

static void put_out(shell_t *sh, const char *s) {
    termtext_t t = TERMTEXT_INIT;
    char out[128 + 3];
    size_t len = strlen(s);
    while (len) {
        size_t n = len < 128 ? len : 128;
        shell_write(sh, out, termtext_filter(&t, (const uint8_t *)s, n, out));
        s += n;
        len -= n;
    }
    shell_write(sh, out, termtext_flush(&t, out));
}

// The folder's card name ("" for INBOX) from what the user typed: INBOX, a name as the server has
// it (modified UTF-7) or as shown (UTF-8), with '/' or '.' between levels. The first whose state
// file exists. False if none has been synced.
static bool resolve(const char *account, const char *folder, char *mapped, size_t cap,
                    char *state, size_t state_cap) {
    if (!folder || !strcasecmp(folder, "INBOX")) {
        mapped[0] = '\0';
        snprintf(state, state_cap, "%s/%s/INBOX.state", MAIL_STATE_DIR, account);
        FILINFO fi;
        return f_stat(state, &fi) == FR_OK;
    }
    char enc[IMAP_TOKEN_MAX + 1];
    const char *forms[2] = {folder, NULL};
    if (mutf7_encode(folder, strlen(folder), enc, sizeof(enc)) && strcmp(enc, folder))
        forms[1] = enc;
    static const char delims[] = {'/', '.'};
    for (size_t f = 0; f < 2 && forms[f]; f++)
        for (size_t d = 0; d < sizeof(delims); d++) {
            if (mail_folder_map(forms[f], strlen(forms[f]), delims[d], mapped, cap) || !mapped[0])
                continue;
            int n = snprintf(state, state_cap, "%s/%s/%s.state", MAIL_STATE_DIR, account, mapped);
            FILINFO fi;
            if (n > 0 && (size_t)n < state_cap && f_stat(state, &fi) == FR_OK)
                return true;
        }
    return false;
}

typedef struct {
    char account[MAIL_NAME_MAX + 1];
    char maildir[MAIL_SYNC_PATH_MAX];
    tzrule_t tz;
    uint32_t i;                         // records left to show (newest first)
    char buf[HEADER_READ + 1];
    mail_fstate_t st;
    mail_rec_t recs[];
} list_job_t;

// Read and parse the folder's state into a new job (or a record for `mail read`). NULL after
// saying why.
static list_job_t *load(shell_t *sh, const char *cmd, const char *account, const char *folder) {
    if (!mail_name_ok(account)) {
        shell_eprintf(sh, "%s: %s: not an account name\n", cmd, account);
        shell_job_failed(sh);
        return NULL;
    }
    if (!sdcard_mount(sh)) {
        shell_job_failed(sh);
        return NULL;
    }
    char mapped[MAIL_FOLDER_MAX + 1], state[MAIL_SYNC_PATH_MAX];
    if (!resolve(account, folder, mapped, sizeof(mapped), state, sizeof(state))) {
        shell_eprintf(sh, "%s: %s: %s hasn't been synced (mail sync %s%s%s)\n", cmd, account,
                      folder ? "that folder" : "INBOX", account, folder ? " " : "",
                      folder ? folder : "");
        shell_job_failed(sh);
        return NULL;
    }
    FIL f;
    if (f_open(&f, state, FA_READ) != FR_OK) {
        shell_eprintf(sh, "%s: the folder's state can't be read\n", cmd);
        shell_job_failed(sh);
        return NULL;
    }
    FSIZE_t size = f_size(&f);
    // The directory is writable from any shell: a state file larger than any real one is refused
    // before anything is allocated for it.
    if (size > MAIL_STATE_FILE_MAX) {
        f_close(&f);
        shell_eprintf(sh, "%s: the folder's state isn't valid (too large); sync it again\n", cmd);
        shell_job_failed(sh);
        return NULL;
    }
    uint32_t n = size >= MAIL_STATE_HEADER ? (uint32_t)((size - MAIL_STATE_HEADER) / 16) : 0;
    if (n > MAIL_STATE_MAX)
        n = MAIL_STATE_MAX;
    list_job_t *j = heap_zalloc(HEAP_MAIL, sizeof(*j) + n * sizeof(mail_rec_t) + (size_t)size);
    if (!j) {
        f_close(&f);
        shell_eprintf(sh, "%s: out of memory\n", cmd);
        shell_job_failed(sh);
        return NULL;
    }
    uint8_t *raw = (uint8_t *)&j->recs[n];
    UINT got = 0;
    FRESULT fr = f_read(&f, raw, (UINT)size, &got);
    f_close(&f);
    j->st.cap = n;
    j->st.r = j->recs;
    if (fr != FR_OK || mail_fstate_parse(raw, got, &j->st) != NULL) {
        heap_release(HEAP_MAIL, j);
        shell_eprintf(sh, "%s: the folder's state isn't valid; sync it again\n", cmd);
        shell_job_failed(sh);
        return NULL;
    }
    snprintf(j->account, sizeof(j->account), "%s", account);
    snprintf(j->maildir, sizeof(j->maildir), "%s/%s%s%s", MAIL_DIR, account,
             mapped[0] ? "/" : "", mapped);
    tzrule_parse(settings()->tz_rule, &j->tz, NULL);    // UTC if none
    j->i = j->st.n;
    return j;
}

static bool msg_file(const list_job_t *j, const mail_rec_t *r, char *out, size_t cap) {
    char name[MAIL_FILE_NAME_MAX + 1];
    if (!mail_maildir_name(r->uid, j->st.uidvalidity, r->name_flags, name, sizeof(name)))
        return false;
    int n = snprintf(out, cap, "%s/cur/%s", j->maildir, name);
    return n > 0 && (size_t)n < cap;
}

// Cut s to at most `max` bytes on a UTF-8 character boundary.
static void cut(char *s, size_t max) {
    size_t n = strlen(s);
    if (n <= max)
        return;
    while (max > 0 && ((unsigned char)s[max] & 0xc0) == 0x80)
        max--;
    s[max] = '\0';
}

// "Ann Smith <ann@example.com>" -> "Ann Smith"; a bare address as it is.
static void sender(char *from) {
    char *lt = strchr(from, '<');
    if (lt && lt > from) {
        *lt = '\0';
        size_t n = strlen(from);
        while (n && (from[n - 1] == ' ' || from[n - 1] == '"'))
            from[--n] = '\0';
        if (from[0] == '"')
            memmove(from, from + 1, strlen(from));
    }
}

static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    if (cancel || j->i == 0) {
        if (!cancel && j->st.n == 0)
            shell_printf(sh, "no messages\n");
        heap_release(HEAP_MAIL, j);
        return false;
    }
    uint32_t num = j->st.n - j->i + 1;
    mail_rec_t *r = &j->st.r[--j->i];
    char path[MAIL_SYNC_PATH_MAX], date[16] = "-", from[64] = "", subject[96] = "";
    size_t got = 0;
    FIL f;
    if (msg_file(j, r, path, sizeof(path)) && f_open(&f, path, FA_READ) == FR_OK) {
        UINT n = 0;
        f_read(&f, j->buf, HEADER_READ, &n);
        f_close(&f);
        got = n;
    }
    char field[200];
    if (mail_header_field(j->buf, got, "Date", field, sizeof(field))) {
        int64_t t;
        if (mail_date_parse(field, &t)) {
            static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
            timeconv_cal_t c;
            timeconv_to_cal(t + tzrule_at(&j->tz, t).offset, &c);
            snprintf(date, sizeof(date), "%s %2d %02d:%02d", mon[(c.month - 1) % 12], c.day,
                     c.hour, c.min);
        }
    }
    if (mail_header_field(j->buf, got, "From", field, sizeof(field))) {
        sender(field);
        cut(field, 20);
        memcpy(from, field, strlen(field) + 1);
    }
    if (mail_header_field(j->buf, got, "Subject", field, sizeof(field))) {
        cut(field, 60);
        memcpy(subject, field, strlen(field) + 1);
    }
    shell_printf(sh, "%4u %c%c%c  %-12s  ", (unsigned)num,
                 r->flags & 1 /* \Seen */ ? ' ' : 'N', r->flags & 4 /* \Flagged */ ? 'F' : ' ',
                 r->flags & 2 /* \Answered */ ? 'A' : ' ', date);
    put_out(sh, got ? from : "(not on the card)");
    shell_printf(sh, "%*s", (int)(22 - (strlen(from) < 22 ? strlen(from) : 22)), "");
    put_out(sh, subject);
    if (r->state & MAIL_REC_HEADER_ONLY)
        shell_printf(sh, "  [header only]");
    shell_printf(sh, "\n");
    return true;
}

void mail_list_cmd(shell_t *sh, const char *account, const char *folder) {
    list_job_t *j = load(sh, "mail list", account, folder);
    if (j)
        shell_run_job(sh, list_step, j);
}

void mail_read_cmd(shell_t *sh, const char *account, const char *number, const char *folder) {
    char *end;
    unsigned long n = strtoul(number, &end, 10);
    if (*end || n == 0) {
        shell_eprintf(sh, "mail read: %s: not a message number (mail list shows them)\n", number);
        shell_job_failed(sh);
        return;
    }
    list_job_t *j = load(sh, "mail read", account, folder);
    if (!j)
        return;
    char path[MAIL_SYNC_PATH_MAX];
    bool ok = n <= j->st.n && msg_file(j, &j->st.r[j->st.n - n], path, sizeof(path));
    uint32_t count = j->st.n;
    heap_release(HEAP_MAIL, j);
    if (!ok) {
        shell_eprintf(sh, "mail read: no message %lu (the folder has %u)\n", n, (unsigned)count);
        shell_job_failed(sh);
        return;
    }
#if SOS_HAVE_PAGER
    edit_view_file(sh, path, "mail read");
#else
    shell_eprintf(sh, "mail read: this build has no pager; the message is %s\n", path);
    shell_job_failed(sh);
#endif
}
