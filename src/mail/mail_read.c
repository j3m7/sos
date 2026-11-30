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
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "mail/account.h"
#include "mail/folder.h"
#include "mail/header.h"
#include "mail/imap.h"
#include "mail/mail_cmd.h"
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
    char state[MAIL_SYNC_PATH_MAX];     // the state file (2d: written back by the changes)
    uint8_t *raw;                       // the file's bytes as read, and room to write it back
    size_t raw_cap;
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
    snprintf(j->state, sizeof(j->state), "%s", state);
    j->raw = raw;
    j->raw_cap = (size_t)size;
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

// The flags as the owner sees them: the server's, with a local change not yet pushed applied.
static unsigned seen_flags(const mail_rec_t *r) {
    unsigned mask = r->pending & 0x1f, values = (r->pending >> 8) & 0x1f;
    return (r->flags & ~mask) | values;
}

// Message n of the list (1 = the newest STORED one), or NULL.
static mail_rec_t *nth(list_job_t *j, unsigned long n) {
    for (uint32_t i = j->st.n; i-- > 0;)
        if ((j->st.r[i].state & MAIL_REC_STORED) && --n == 0)
            return &j->st.r[i];
    return NULL;
}

static uint32_t visible(const list_job_t *j) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < j->st.n; i++)
        k += (j->st.r[i].state & MAIL_REC_STORED) != 0;
    return k;
}

static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    while (!cancel && j->i > 0 && !(j->st.r[j->i - 1].state & MAIL_REC_STORED))
        j->i--;                             // deleted or moved here: not listed
    if (cancel || j->i == 0) {
        if (!cancel && visible(j) == 0)
            shell_printf(sh, "no messages\n");
        heap_release(HEAP_MAIL, j);
        return false;
    }
    mail_rec_t *r = &j->st.r[--j->i];
    unsigned long num = 0;
    for (uint32_t i = j->i; i < j->st.n; i++)
        num += (j->st.r[i].state & MAIL_REC_STORED) != 0;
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
    unsigned fl = seen_flags(r);
    shell_printf(sh, "%4lu %c%c%c  %-12s  ", num, fl & IMAP_FLAG_SEEN ? ' ' : 'N',
                 fl & IMAP_FLAG_FLAGGED ? 'F' : ' ', fl & IMAP_FLAG_ANSWERED ? 'A' : ' ', date);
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

// --- changes made here (2d, email-sync.md §6a) ---------------------------------------------------

// The state back to its file, staged (files/stage.h). False after saying why.
static bool save(shell_t *sh, const char *cmd, list_job_t *j) {
    size_t n = mail_fstate_write(&j->st, j->raw, j->raw_cap);
    stage_t stage;
    FRESULT fr = n ? stage_open(&stage, j->state) : FR_INVALID_PARAMETER;
    if (fr == FR_OK) {
        UINT wrote = 0;
        fr = f_write(&stage.f, j->raw, (UINT)n, &wrote);
        if (fr == FR_OK && wrote != n)
            fr = FR_DENIED;
        if (fr == FR_OK)
            fr = stage_commit(&stage);
        else
            stage_abort(&stage);
    }
    if (fr != FR_OK) {
        shell_eprintf(sh, "%s: the folder's state can't be saved: %s\n", cmd, files_error(fr));
        shell_job_failed(sh);
        return false;
    }
    return true;
}

// Number argument to a message of the folder; NULL after saying why.
static mail_rec_t *message(shell_t *sh, const char *cmd, list_job_t *j, const char *number) {
    char *end;
    unsigned long n = strtoul(number, &end, 10);
    mail_rec_t *r = (*end || n == 0) ? NULL : nth(j, n);
    if (!r) {
        shell_eprintf(sh, "%s: no message %s (mail list shows them; the folder has %u)\n", cmd,
                      number, (unsigned)visible(j));
        shell_job_failed(sh);
    }
    return r;
}

// One flag to `value`, in the order that loses nothing on a cut (§6a): the change saved, the
// file renamed, its name saved. True if done (or already so).
static bool set_flag(shell_t *sh, const char *cmd, list_job_t *j, mail_rec_t *r, unsigned flag,
                     bool value) {
    if (((seen_flags(r) & flag) != 0) == value)
        return true;
    unsigned bit = 0;
    while ((1u << bit) != flag)
        bit++;
    r->pending |= (uint16_t)(1u << bit);
    if (value)
        r->pending |= (uint16_t)(1u << (8 + bit));
    else
        r->pending &= (uint16_t)~(1u << (8 + bit));
    if (!save(sh, cmd, j))                                  // (a)
        return false;
    char from[MAIL_SYNC_PATH_MAX], to[MAIL_SYNC_PATH_MAX];
    uint8_t name_now = r->name_flags;
    r->name_flags = (uint8_t)(seen_flags(r) & 0x1f);
    bool named = msg_file(j, r, to, sizeof(to));
    r->name_flags = name_now;
    if (!named || !msg_file(j, r, from, sizeof(from)) || f_rename(from, to) != FR_OK)
        return true;                        // the change is saved and pushed; the name waits
    r->name_flags = (uint8_t)(seen_flags(r) & 0x1f);        // (b) done
    return save(sh, cmd, j);                                // (c)
}

static bool take_lock(shell_t *sh, const char *cmd) {
    if (mail_lock_take())
        return true;
    shell_eprintf(sh, "%s: busy: a mail command is running in another shell\n", cmd);
    shell_job_failed(sh);
    return false;
}

void mail_read_cmd(shell_t *sh, const char *account, const char *number, const char *folder) {
    if (!take_lock(sh, "mail read"))
        return;
    list_job_t *j = load(sh, "mail read", account, folder);
    mail_rec_t *r = j ? message(sh, "mail read", j, number) : NULL;
    char path[MAIL_SYNC_PATH_MAX];
    bool ok = r != NULL;
    if (ok && !(r->state & MAIL_REC_HEADER_ONLY))   // read: \Seen (not for a header only)
        set_flag(sh, "mail read", j, r, IMAP_FLAG_SEEN, true);
    ok = ok && msg_file(j, r, path, sizeof(path));
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
    if (!ok)
        return;
#if SOS_HAVE_PAGER
    edit_view_file(sh, path, "mail read");
#else
    shell_eprintf(sh, "mail read: this build has no pager; the message is %s\n", path);
    shell_job_failed(sh);
#endif
}

void mail_flag_cmd(shell_t *sh, const char *account, const char *number, const char *what,
                   const char *folder) {
    static const struct {
        const char *word;
        unsigned flag;
        bool value;
    } words[] = {{"seen", IMAP_FLAG_SEEN, true}, {"unseen", IMAP_FLAG_SEEN, false},
                 {"flagged", IMAP_FLAG_FLAGGED, true}, {"unflagged", IMAP_FLAG_FLAGGED, false}};
    size_t w = 0;
    while (w < sizeof(words) / sizeof(words[0]) && strcmp(words[w].word, what) != 0)
        w++;
    if (w == sizeof(words) / sizeof(words[0])) {
        shell_eprintf(sh, "mail flag: %s: seen, unseen, flagged or unflagged\n", what);
        shell_job_failed(sh);
        return;
    }
    if (!take_lock(sh, "mail flag"))
        return;
    list_job_t *j = load(sh, "mail flag", account, folder);
    mail_rec_t *r = j ? message(sh, "mail flag", j, number) : NULL;
    if (r && set_flag(sh, "mail flag", j, r, words[w].flag, words[w].value))
        shell_printf(sh, "mail: message %s %s; sent at the next sync\n", number, what);
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
}

// The record out of the list and its file off the card, in that order (§6a): DELETE or MOVE
// saved first, then the file deleted (a cut between leaves a file the reconcile pass deletes).
static bool take_away(shell_t *sh, const char *cmd, list_job_t *j, mail_rec_t *r, uint8_t state,
                      uint8_t move_to) {
    char path[MAIL_SYNC_PATH_MAX];
    bool have_path = msg_file(j, r, path, sizeof(path));
    r->state = state;
    r->move_to = move_to;
    r->pending = 0;
    if (!save(sh, cmd, j))
        return false;
    if (have_path)
        f_unlink(path);
    return true;
}

// D-2d-1 asks first in Trash: what the question is about.
static struct {
    char account[MAIL_NAME_MAX + 1], number[12], folder[IMAP_TOKEN_MAX + 1];
    bool has_folder;
} asked;

static void delete_now(shell_t *sh, const char *account, const char *number, const char *folder,
                       bool confirmed);

static void delete_answer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!answer || (strcmp(answer, "y") && strcmp(answer, "yes"))) {
        shell_printf(sh, "mail delete: nothing deleted\n");
        return;
    }
    delete_now(sh, asked.account, asked.number, asked.has_folder ? asked.folder : NULL, true);
}

static void delete_now(shell_t *sh, const char *account, const char *number, const char *folder,
                       bool confirmed) {
    if (!take_lock(sh, "mail delete"))
        return;
    list_job_t *j = load(sh, "mail delete", account, folder);
    mail_rec_t *r = j ? message(sh, "mail delete", j, number) : NULL;
    if (r && j->st.trash && !confirmed) {
        snprintf(asked.account, sizeof(asked.account), "%s", account);
        snprintf(asked.number, sizeof(asked.number), "%s", number);
        asked.has_folder = folder != NULL;
        snprintf(asked.folder, sizeof(asked.folder), "%s", folder ? folder : "");
        heap_release(HEAP_MAIL, j);
        mail_lock_release();
        shell_ask(sh, "This is the Trash: delete permanently (it can't be undone)? [y/N] ",
                  false, delete_answer, NULL);
        return;
    }
    if (r && take_away(sh, "mail delete", j, r, MAIL_REC_DELETE, 0))
        shell_printf(sh, "mail: message %s deleted here; %s at the next sync\n", number,
                     j->st.trash ? "deleted for good on the server" : "moved to Trash");
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
}

void mail_delete_cmd(shell_t *sh, const char *account, const char *number, const char *folder) {
    delete_now(sh, account, number, folder, false);
}

bool mail_move_local(shell_t *sh, const char *account, const char *number, const char *folder,
                     unsigned target) {
    list_job_t *j = load(sh, "mail move", account, folder);
    mail_rec_t *r = j ? message(sh, "mail move", j, number) : NULL;
    bool ok = r && take_away(sh, "mail move", j, r, MAIL_REC_MOVE, (uint8_t)target);
    heap_release(HEAP_MAIL, j);
    return ok;
}
