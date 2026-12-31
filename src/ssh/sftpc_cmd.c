// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `scp` and `sftp` (see sftpc_cmd.h): one file at a time between the card and another machine.
//
// Both are one job on sshc_run.h's connection. A plan says what comes next: scp's is its words,
// sftp's the line typed. A download is written to <file>.part, private, and takes its name when it is
// complete (as fetch's); an upload writes the remote file in place.

#include "ssh/sftpc_cmd.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/files.h"
#include "files/partname.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "net/fetchline.h"
#include "shell/progline.h"
#include "shell/words.h"
#include "ssh/sftpc.h"
#include "ssh/sshc_run.h"

#define STEP_US    5000
#define SILENCE_US 60000000             // a transfer without a byte
#define LOCAL_MAX  256                  // as the file commands: a path of up to 255 bytes
#define LIST_ROOM  (SFTPC_NAMES * (SFTPC_NAME_MAX + 3))    // names, or lines: "/", "\r\n"
_Static_assert(LIST_ROOM <= SHELL_ROOM_MAX && SFTPC_LINE_MAX <= SFTPC_NAME_MAX, "it can be had");
#define REMOTE_MAX (SFTPC_PATH_MAX + 1)

void sftpc_help(shell_t *sh) {
    shell_printf(sh, "scp <file>... [<user>@]<host>:[<path>]  copy files to another machine, or back\n");
    shell_printf(sh, "sftp [<user>@]<host>  the same from a prompt: ls, cd, get, put, ...\n");
}

// What the running operation is for.
typedef enum {
    DO_NEXT,                            // nothing runs: what the plan says
    DO_VERSION,
    DO_HOME,                            // sftp: where it starts
    DO_TARGET,                          // scp: is the remote target a directory?
    DO_GET_STAT, DO_GET,
    DO_PUT_STAT, DO_PUT,
    DO_CD, DO_CD_STAT,                  // the path made whole, then: is it a directory?
    DO_LIST,
    DO_SIMPLE,
} doing_t;

typedef struct {
    const char *cmd;                    // "scp", "sftp"
    shell_t *sh;                        // while a step runs, for the callbacks
    sshc_t *c;
    sftpc_t s;
    doing_t doing;
    bool started, prompt, force, any_failed;
    bool long_list;
    uint64_t last_us, last_count;       // when something last moved
    // The file on the card.
    const fs_cred_t *who;
    fs_file_t f;
    fs_id_t part_id;                // the .part made: only this one is installed or deleted
    bool open, created, held;
    files_hold_t hold;
    uint64_t synced_at, start_us;
    progline_t line;
    fetchline_rate_t rate;
    char local[LOCAL_MAX], part[LOCAL_MAX];
    char remote[REMOTE_MAX], remote2[REMOTE_MAX];
    // sftp: where it is, here and there.
    char lcwd[LOCAL_MAX], rcwd[REMOTE_MAX];
    // scp: the sources, one after another in `words`, and the target.
    bool to_remote, target_dir;
    unsigned next, count;
    const char *at, *target;
    char words[];
} xfer_t;

// --- the file on the card ----------------------------------------------------------------------------

// Closes it; a download that isn't in place is taken away.
static void drop_file(xfer_t *x) {
    if (x->open)
        fs_close(&x->f);
    if (x->created && !files_card_changed(x->hold))
        files_remove_made(x->sh, x->cmd, x->who, x->part, &x->part_id);
    if (x->held)
        files_release(x->hold);
    x->open = x->created = x->held = false;
}

static void xfer_done(void *arg) {
    drop_file(arg);
    heap_release(HEAP_FILES, arg);
}

// "<cmd>: <name>: <why>", the name's control characters replaced; the command has failed.
static void failed(xfer_t *x, const char *name, const char *why) {
    progline_clear(&x->line, x->sh);
    shell_eprintf(x->sh, "%s: ", x->cmd);
    files_put_name(x->sh, 1, name);
    shell_eprintf(x->sh, ": %s\n", why);
    x->any_failed = true;
}

static __attribute__((noinline)) fs_err_t kind_of(const xfer_t *x, const char *path, uint8_t *kind) {
    fs_stat_t st;
    fs_err_t err = fs_stat(x->who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    return err;
}

static bool is_dir(const xfer_t *x, const char *path) {
    uint8_t kind;
    return !strcmp(path, "/") || (kind_of(x, path, &kind) == FS_OK && kind == FS_KIND_DIR);
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// Where a download of x->remote goes: `to` (against `cwd`), or its name in it if that is a
// directory. NULL, or why it can't.
static const char *local_target(xfer_t *x, const char *cwd, const char *to) {
    if (!path_resolve(cwd, to, x->part, sizeof(x->part)))
        return "path too long";
    if (!sdcard_mount(x->sh))
        return "no card";
    if (is_dir(x, x->part)) {
        const char *name = base_name(x->remote), *bad = path_remote_name_check(name);
        if (bad)
            return bad;
        if (!path_join(x->part, name, x->local, sizeof(x->local)))
            return "path too long";
    } else
        snprintf(x->local, sizeof(x->local), "%s", x->part);
    if (!part_name(x->part, sizeof(x->part), x->local))
        return "path too long";
    uint8_t kind;
    if (kind_of(x, x->local, &kind) == FS_OK) {
        if (kind == FS_KIND_DIR)
            return "is a directory";
        if (!x->force)
            return "exists (-f replaces it)";
    }
    return NULL;
}

static const char *sink(void *arg, const uint8_t *data, size_t len) {
    xfer_t *x = arg;
    size_t put;
    fs_err_t err = fs_write(&x->f, data, len, &put);
    if (err == FS_OK && put != len)
        err = FS_NOSPC;
    if (err == FS_OK)
        err = files_sync_if_due(&x->f, &x->synced_at);
    return err == FS_OK ? NULL : fs_strerror(err);
}

static const char *source(void *arg, uint8_t *data, size_t len, size_t *got) {
    xfer_t *x = arg;
    fs_err_t err = fs_read(&x->f, data, len, got);
    return err == FS_OK ? NULL : fs_strerror(err);
}

static void moving(xfer_t *x) {
    x->start_us = x->synced_at = time_us_64();
    fetchline_rate_start(&x->rate, x->start_us);
    progline_start(&x->line, x->sh, true);
}

// The file is known to be there: open the .part and ask for it. False after saying why.
static bool start_get(xfer_t *x) {
    if (SFTPC_IS_DIR(&x->s.attrs)) {
        failed(x, x->remote, "is a directory");
        return false;
    }
    x->hold = files_hold();
    x->held = true;
    files_note_change(x->sh, x->local);
    files_note_change(x->sh, x->part);
    // A new file only: a .part already there is someone's.
    fs_err_t err = files_open_new(&x->f, x->who, x->part, &x->part_id);
    if (err != FS_OK) {
        if (err == FS_EXIST) {
            files_part_exists(x->sh, x->cmd, x->part);
            x->any_failed = true;
        } else
            failed(x, x->part, fs_strerror(err));
        drop_file(x);
        return false;
    }
    x->open = x->created = true;
    moving(x);
    // The size the server gave, for the progress line and the end; 0 says nothing (/proc's files).
    uint64_t size = x->s.attrs.has_size ? x->s.attrs.size : 0;
    bool ok = sftpc_get(&x->s, x->remote, sink, x);
    x->s.attrs.size = size;
    x->s.attrs.has_size = size > 0;
    return ok;
}

static bool start_put(xfer_t *x) {
    uint8_t kind;
    const char *why = NULL;
    if (!sdcard_mount(x->sh))
        why = "no card";
    else if (kind_of(x, x->local, &kind) == FS_OK && kind == FS_KIND_DIR)
        why = "is a directory";
    else {
        x->hold = files_hold();
        x->held = true;
        fs_err_t err = fs_open(&x->f, x->who, x->local, FS_O_READ);
        x->open = err == FS_OK;
        why = err == FS_OK ? NULL : fs_strerror(err);
    }
    if (why) {
        failed(x, x->local, why);
        drop_file(x);
        return false;
    }
    moving(x);
    // The size, for the progress line.
    memset(&x->s.attrs, 0, sizeof(x->s.attrs));
    if (sftpc_put(&x->s, x->remote, source, x)) {
        x->s.attrs.size = fs_size(&x->f);
        x->s.attrs.has_size = true;
        return true;
    }
    failed(x, x->remote, sftpc_error(&x->s));
    drop_file(x);
    return false;
}

static void summary(xfer_t *x, const char *what, const char *name) {
    uint64_t us = time_us_64() - x->start_us;
    char took[PROGLINE_FMT];
    progline_clear(&x->line, x->sh);
    shell_eprintf(x->sh, "%s ", what);
    files_put_name(x->sh, 1, name);
    shell_eprintf(x->sh, ": %llu bytes in %s (%u KB/s)\n", (unsigned long long)x->s.moved,
                  progline_time(took, us), progline_rate_kbs(x->s.moved, us));
}

// The download has ended: closed, and put in place. One that is cut short never replaces a file.
static void got_file(xfer_t *x) {
    fs_err_t err = fs_close(&x->f);
    x->open = false;
    const char *why = err == FS_OK ? NULL : fs_strerror(err);
    bool cut = x->s.attrs.has_size && x->s.moved < x->s.attrs.size;
    char said[112];
    uint8_t kind;
    if (!why && cut && kind_of(x, x->local, &kind) != FS_NOENT) {
        snprintf(said, sizeof(said), "left as it was: only %llu of %llu bytes came, and they are deleted",
                 (unsigned long long)x->s.moved, (unsigned long long)x->s.attrs.size);
        why = said;
    }
    if (!why) {
        files_install_t r = files_install_part(x->sh, x->cmd, "download", x->part, &x->part_id,
                                               x->local, x->force && !cut, FS_MODE_FILE, &why);
        if (r == FILES_INSTALLED)
            why = NULL;
        if (r != FILES_NOT_INSTALLED)
            x->created = false;                 // in place, or kept and said where
    }
    if (why)
        failed(x, x->local, why);
    else {
        summary(x, "saved", x->local);
        if (cut) {
            shell_eprintf(x->sh, "%s: that isn't all of it: the server said %llu bytes\n", x->cmd,
                          (unsigned long long)x->s.attrs.size);
            x->any_failed = true;
        }
    }
    drop_file(x);
}

// --- sftp's lines --------------------------------------------------------------------------------------

// `path` as seen from `cwd`; "~" is the login's own directory, where a path without a '/' starts.
static bool remote_path(char out[REMOTE_MAX], const char *cwd, const char *path) {
    int n;
    if (path[0] == '~' && (path[1] == '/' || !path[1]))
        n = snprintf(out, REMOTE_MAX, "%s", path[1] && path[2] ? path + 2 : ".");
    else if (path[0] == '/' || !cwd[0])
        n = snprintf(out, REMOTE_MAX, "%s", path[0] ? path : ".");
    else
        n = snprintf(out, REMOTE_MAX, "%s%s%s", cwd, strcmp(cwd, "/") ? "/" : "", path);
    return n < REMOTE_MAX;
}

// The remote name for x->local under `to`, a directory.
static bool under(char out[REMOTE_MAX], const char *to, const char *name) {
    size_t n = strlen(to);
    const char *slash = n && to[n - 1] == '/' ? "" : "/";
    return snprintf(out, REMOTE_MAX, "%s%s%s", to, slash, name) < REMOTE_MAX;
}

static bool each_name(void *arg, const char *name, const char *line, const sftpc_attrs_t *a) {
    xfer_t *x = arg;
    if (name[0] == '.' && !x->long_list)
        return true;
    files_put_name(x->sh, 0, x->long_list && line[0] ? line : name);
    if (!x->long_list && SFTPC_IS_DIR(a))
        shell_write(x->sh, "/", 1);
    shell_write(x->sh, "\n", 1);
    return true;
}

static const char sftp_help[] =
    "ls [-l] [<dir>]            what is there (-l: sizes, dates and hidden files)\n"
    "cd <dir>, pwd              the directory there\n"
    "lcd <dir>, lpwd            the directory on the card\n"
    "get [-f] <file> [<to>]     copy a file to the card (-f: replace the one there)\n"
    "put <file> [<to>]          copy a file from the card, replacing one there\n"
    "mkdir, rmdir <dir>; rm <file>; rename <old> <new>\n"
    "bye                        the end (also Ctrl-D)\n";

// Carries out a line. NULL, or what is wrong with it.
static const char *do_line(xfer_t *x, int n, char **w) {
    static const struct {
        const char *name;
        unsigned char least, most;      // arguments, an option not counted
    } table[] = {
        {"ls", 0, 1}, {"cd", 1, 1}, {"pwd", 0, 0}, {"lcd", 1, 1}, {"lpwd", 0, 0}, {"get", 1, 2},
        {"put", 1, 2}, {"mkdir", 1, 1}, {"rmdir", 1, 1}, {"rm", 1, 1}, {"rename", 2, 2},
        {"help", 0, 0}, {"?", 0, 0},
    };
    const char *cmd = w[0];
    unsigned i = 0;
    while (i < sizeof(table) / sizeof(table[0]) && strcmp(cmd, table[i].name))
        i++;
    if (i == sizeof(table) / sizeof(table[0]))
        return "no such command ('help' lists them)";
    bool option = n > 1 && ((!strcmp(cmd, "ls") && !strcmp(w[1], "-l")) ||
                            (!strcmp(cmd, "get") && !strcmp(w[1], "-f")));
    char **a = w + 1 + option;
    n -= 1 + option;
    if (n < table[i].least || n > table[i].most || (n && a[0][0] == '-' && !option))
        return "wrong arguments ('help' shows them)";
    bool local = !strcmp(cmd, "put") || !strcmp(cmd, "lcd");
    if (n && !local && !remote_path(x->remote, x->rcwd, a[0]))
        return "path too long";
    bool ok = true;
    switch (i) {
    case 0:
        x->long_list = option;
        x->doing = DO_LIST;
        if (!n)
            snprintf(x->remote, sizeof(x->remote), "%s", x->rcwd);
        ok = sftpc_list(&x->s, x->remote, each_name, x);
        break;
    case 1:
        x->doing = DO_CD;
        ok = sftpc_realpath(&x->s, x->remote);
        break;
    case 2:
        files_put_name(x->sh, 0, x->rcwd);
        shell_write(x->sh, "\n", 1);
        break;
    case 3:
        if (!path_resolve(x->lcwd, a[0], x->local, sizeof(x->local)))
            return "path too long";
        if (!sdcard_mount(x->sh) || !is_dir(x, x->local))
            return "not a directory on the card";
        snprintf(x->lcwd, sizeof(x->lcwd), "%s", x->local);
        break;
    case 4:
        files_put_name(x->sh, 0, x->lcwd);
        shell_write(x->sh, "\n", 1);
        break;
    case 5: {
        x->force = option;
        const char *why = local_target(x, x->lcwd, n > 1 ? a[1] : "");
        if (why) {
            failed(x, x->local[0] ? x->local : a[0], why);
            return NULL;
        }
        x->doing = DO_GET_STAT;
        ok = sftpc_stat(&x->s, x->remote);
        break;
    }
    case 6:
        if (!path_resolve(x->lcwd, a[0], x->local, sizeof(x->local)) ||
            !remote_path(x->remote, x->rcwd, n > 1 ? a[1] : base_name(x->local)))
            return "path too long";
        x->doing = DO_PUT_STAT;
        ok = sftpc_stat(&x->s, x->remote);
        break;
    case 7: x->doing = DO_SIMPLE; ok = sftpc_mkdir(&x->s, x->remote); break;
    case 8: x->doing = DO_SIMPLE; ok = sftpc_rmdir(&x->s, x->remote); break;
    case 9: x->doing = DO_SIMPLE; ok = sftpc_remove(&x->s, x->remote); break;
    case 10:
        if (!remote_path(x->remote2, x->rcwd, a[1]))
            return "path too long";
        x->doing = DO_SIMPLE;
        ok = sftpc_rename(&x->s, x->remote, x->remote2);
        break;
    default:
        shell_write(x->sh, sftp_help, sizeof(sftp_help) - 1);
    }
    if (!ok) {
        x->doing = DO_NEXT;
        return sftpc_error(&x->s);
    }
    return NULL;
}

static bool on_line(shell_t *sh, char *text, void *arg) {
    xfer_t *x = arg;
    x->sh = sh;
    if (!text) {                                // Ctrl-D
        shell_write(sh, "\n", 1);
        return false;
    }
    words_t w;
    const char *why = words_split_any(text, &w);
    x->local[0] = '\0';
    x->last_us = time_us_64();
    if (!why && !w.n)
        return true;
    if (!why && w.n == 1 && (!strcmp(w.v[0], "bye") || !strcmp(w.v[0], "exit") ||
                             !strcmp(w.v[0], "quit")))
        return false;
    if (!why)
        why = do_line(x, w.n, w.v);
    if (why)
        shell_eprintf(sh, "sftp: %s\n", why);
    return true;
}

// --- the plan ------------------------------------------------------------------------------------------

static const char *next_word(xfer_t *x) {
    const char *w = x->at;
    x->at += strlen(w) + 1;
    x->next++;
    return w;
}

// scp's next source: an operation started, or false when all are done.
static bool next_source(xfer_t *x) {
    while (x->next < x->count) {
        const char *w = next_word(x), *why = NULL;
        x->local[0] = x->remote[0] = '\0';
        if (x->to_remote) {
            if (!path_resolve(x->lcwd, w, x->local, sizeof(x->local)))
                why = "path too long";
            else if (x->target_dir ? !under(x->remote, x->target, base_name(x->local))
                                   : !remote_path(x->remote, "", x->target))
                why = "path too long";
            if (!why) {
                if (start_put(x)) {
                    x->doing = DO_PUT;
                    return true;
                }
                continue;
            }
        } else {
            size_t n;
            const char *path;
            sshc_is_remote(w, &n, &path);
            why = !remote_path(x->remote, "", path) ? "path too long"
                                                    : local_target(x, x->lcwd, x->target);
            if (!why && !sftpc_stat(&x->s, x->remote))
                why = sftpc_error(&x->s);
            if (!why) {
                x->doing = DO_GET_STAT;
                return true;
            }
            w = x->local[0] ? x->local : path;
        }
        failed(x, w, why);
    }
    return false;
}

// An operation has ended well, or was refused.
static void after(xfer_t *x, bool ok) {
    doing_t was = x->doing;
    x->doing = DO_NEXT;
    const char *why = ok ? NULL : sftpc_error(&x->s);
    switch (was) {
    case DO_NEXT:
        break;
    case DO_VERSION:
        if (x->prompt) {
            x->doing = DO_HOME;
            sftpc_realpath(&x->s, x->rcwd[0] ? x->rcwd : ".");
        } else if (x->to_remote) {
            x->doing = DO_TARGET;
            remote_path(x->remote, "", x->target);
            sftpc_stat(&x->s, x->remote);
        }
        break;
    case DO_TARGET: {
        size_t n = strlen(x->target);
        x->target_dir = ok && SFTPC_IS_DIR(&x->s.attrs);
        if (x->target_dir) {
            snprintf(x->remote2, sizeof(x->remote2), "%s", x->remote);
            x->target = x->remote2;
        } else if (x->count > 1 || (n && x->target[n - 1] == '/')) {
            failed(x, x->target, ok ? "not a directory" : why);
            x->next = x->count;
        }
        break;
    }
    case DO_HOME:
    case DO_CD:
        if (ok) {
            snprintf(x->remote, sizeof(x->remote), "%s", x->s.path);
            x->doing = DO_CD_STAT;
            sftpc_stat(&x->s, x->remote);
        } else if (was == DO_CD)
            failed(x, x->remote, why);
        else
            snprintf(x->rcwd, sizeof(x->rcwd), ".");
        break;
    case DO_CD_STAT:
        if (ok && (!x->s.attrs.has_mode || SFTPC_IS_DIR(&x->s.attrs)))
            snprintf(x->rcwd, sizeof(x->rcwd), "%s", x->remote);
        else
            failed(x, x->remote, ok ? "not a directory" : why);
        break;
    case DO_GET_STAT:
        if (!ok)
            failed(x, x->remote, why);
        else if (start_get(x))
            x->doing = DO_GET;
        break;
    case DO_GET:
        if (ok)
            got_file(x);
        else {
            failed(x, x->remote, why);
            drop_file(x);
        }
        break;
    case DO_PUT_STAT:                           // into a directory: under its own name
        if (ok && SFTPC_IS_DIR(&x->s.attrs)) {
            snprintf(x->remote2, sizeof(x->remote2), "%s", x->remote);
            if (!under(x->remote, x->remote2, base_name(x->local))) {
                failed(x, x->remote2, "path too long");
                break;
            }
        }
        if (start_put(x))
            x->doing = DO_PUT;
        break;
    case DO_PUT:
        if (ok)
            summary(x, "sent", x->local);
        else
            failed(x, x->remote, why);          // what arrived of it stays there
        drop_file(x);
        break;
    case DO_LIST:
        if (ok && x->s.cut)
            shell_eprintf(x->sh, "(it has more than %d entries: the rest is left out)\n",
                          SFTPC_LIST_MAX);
        // fall through
    case DO_SIMPLE:
        if (!ok)
            failed(x, x->remote, why);
        break;
    }
}

// The server's own complaints. What the terminal has no room for now is left out.
static void complaint(xfer_t *x, const char *text, size_t n) {
    progline_clear(&x->line, x->sh);
    size_t room = sshc_run_room(x->sh, true);
    shell_ewrite(x->sh, text, n < room ? n : room);
}

static size_t io_read(void *io, void *buf, size_t len) {
    xfer_t *x = io;
    // First what is here of them, not in pieces of what is asked for here.
    char text[256];
    for (size_t n; (n = sshc_read_err(x->c, text, sizeof(text))) > 0;)
        complaint(x, text, n);
    bool err;
    size_t n = sshc_read(x->c, buf, len, &err);
    if (!err)
        return n;
    complaint(x, buf, n);                       // it came just now
    return 0;
}

static size_t io_write(void *io, const void *buf, size_t len) {
    return sshc_write(((xfer_t *)io)->c, buf, len);
}

static void draw(xfer_t *x) {
    if (x->doing != DO_GET && x->doing != DO_PUT)
        return;
    uint64_t now = time_us_64(), bps = fetchline_rate_bps(&x->rate, now, x->s.moved);
    if (!progline_due(&x->line, x->sh))
        return;
    char text[96];
    fetchline_text(text, sizeof(text), x->s.moved, x->s.attrs.has_size, x->s.attrs.size,
                   now - x->start_us, bps);
    progline_draw(&x->line, x->sh, text, NULL);
}

static void xfer_ended(shell_t *sh, void *arg) {
    progline_clear(&((xfer_t *)arg)->line, sh);
}

static bool over(xfer_t *x, const char *why) {
    progline_clear(&x->line, x->sh);
    if (why)
        shell_eprintf(x->sh, "%s: %s%s\n", x->cmd, why, x->created ? "; nothing saved" : "");
    if (why || (x->any_failed && !x->prompt))
        shell_job_failed(x->sh);
    return false;
}

static bool xfer_work(shell_t *sh, sshc_t *c, sshc_state_t state, void *arg) {
    xfer_t *x = arg;
    x->sh = sh;
    x->c = c;
    uint64_t t0 = time_us_64();
    if (!x->started) {
        x->started = true;
        x->doing = DO_VERSION;
        x->last_us = t0;
        sftpc_init(&x->s, &(sftpc_io_t){io_read, io_write, x});
    }
    if (x->held && files_card_changed(x->hold))
        return over(x, FILES_CARD_CHANGED);
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (x->doing == DO_NEXT) {
            if (x->prompt) {
                sshc_run_ask(sh, "sftp> ", on_line);
                return true;
            }
            if (!next_source(x))
                return over(x, NULL);
        }
        if (x->doing == DO_LIST && !shell_job_room(sh, LIST_ROOM))
            return true;
        sftpc_result_t r = sftpc_step(&x->s, 1);
        uint64_t count = x->s.received + x->s.moved;
        if (count != x->last_count) {
            x->last_count = count;
            x->last_us = time_us_64();
        }
        if (r == SFTPC_DEAD)
            return over(x, sftpc_error(&x->s));
        if (r != SFTPC_BUSY) {
            after(x, r == SFTPC_DONE);
            continue;
        }
        if (x->s.waiting) {                     // nothing more came: the network's turn
            state = sshc_poll(c);
            if (state == SSHC_CLOSED)
                return over(x, "the server ended the connection (does it have SFTP?)");
            if (state == SSHC_FAILED)
                return over(x, sshc_error(c));
            if (time_us_64() - x->last_us > SILENCE_US)
                return over(x, "nothing has come for 60 s");
            draw(x);
            sshc_run_wait(sh, c);
            return true;
        }
    }
    draw(x);
    shell_job_ready(sh);
    return true;
}

// --- the commands ---------------------------------------------------------------------------------------

static void usage(shell_t *sh, const char *cmd, const char *why) {
    if (why)
        shell_eprintf(sh, "%s: %s\n", cmd, why);
    if (!strcmp(cmd, "scp"))
        shell_eprintf(sh, "usage: scp [-f] [-P <port>] <file>... [<user>@]<host>:[<path>]\n"
                          "       scp [-f] [-P <port>] [<user>@]<host>:<file>... <path>\n");
    else
        shell_eprintf(sh, "usage: sftp [-P <port>] [<user>@]<host>[:<dir>]\n");
    shell_job_misused(sh);
}

// The options both take. The first word after them, or -1 after saying what is wrong.
static int options(shell_t *sh, int argc, char **argv, bool *force, uint16_t *port) {
    int i = 1;
    *port = 22;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (force && !strcmp(argv[i], "-f"))
            *force = true;
        else if (argv[i][1] == 'P') {
            const char *v = argv[i][2] ? argv[i] + 2 : ++i < argc ? argv[i] : "";
            if (!sshc_port_parse(v, port)) {
                usage(sh, argv[0], "a port is 1 to 65535");
                return -1;
            }
        } else {
            usage(sh, argv[0], "unknown option");
            return -1;
        }
    }
    return i;
}

static xfer_t *make(shell_t *sh, const char *cmd, size_t words) {
    xfer_t *x = heap_zalloc(HEAP_FILES, sizeof(*x) + words);
    if (!x) {
        shell_eprintf(sh, "%s: out of memory\n", cmd);
        shell_job_failed(sh);
        return NULL;
    }
    x->cmd = cmd;
    x->who = files_cred(sh);
    snprintf(x->lcwd, sizeof(x->lcwd), "%s", sh->cwd);
    return x;
}

static void run(shell_t *sh, xfer_t *x, const sshc_target_t *to, uint16_t port) {
    sshc_start_t s = {.cmd = x->cmd, .to = *to, .what = SSHC_SFTP, .work = xfer_work,
                      .ended = xfer_ended, .done = xfer_done, .arg = x};
    s.to.port = port;
    sshc_run(sh, &s);
}

static void scp(shell_t *sh, int argc, char **argv) {
    bool force = false;
    uint16_t port;
    int i = options(sh, argc, argv, &force, &port);
    if (i < 0)
        return;
    if (argc - i < 2) {
        usage(sh, "scp", NULL);
        return;
    }
    // One side is remote: the target, or every source, all of them on one host.
    size_t n, size = 0;
    const char *path, *last = argv[argc - 1], *why = NULL;
    sshc_target_t to = {0}, t;
    bool up = sshc_is_remote(last, &n, &path);
    if (up)
        why = sshc_target_parse(last, n, &to);
    for (int k = i; k < argc && !why; k++) {
        size += strlen(argv[k]) + 1;
        if (k == argc - 1)
            break;
        if (sshc_is_remote(argv[k], &n, &path) == up)
            why = up ? "it copies to or from another machine, not between two"
                     : "neither side is another machine (<host>:<path>); 'cp' copies on the card";
        else if (!up && !(why = sshc_target_parse(argv[k], n, k == i ? &to : &t)) && k > i &&
                 (strcmp(t.host, to.host) || strcmp(t.user, to.user)))
            why = "one machine at a time";
        else if (!argv[k][0])
            why = "an empty file name";
    }
    if (why) {
        usage(sh, "scp", why);
        return;
    }
    xfer_t *x = make(sh, "scp", size);
    if (!x)
        return;
    char *w = x->words;
    for (int k = i; k < argc; k++) {
        size_t len = strlen(argv[k]) + 1;
        if (k == argc - 1)
            x->target = w;
        memcpy(w, argv[k], len);
        w += len;
    }
    if (up) {
        sshc_is_remote(x->target, &n, &path);
        x->target = path;
    }
    x->at = x->words;
    x->count = (unsigned)(argc - i - 1);
    x->to_remote = up;
    x->force = force;
    if (!up && x->count > 1) {          // said before anything is asked of the other machine
        uint8_t kind;
        fs_err_t err = FS_OK;
        x->sh = sh;
        bool card = sdcard_mount(sh);   // it says why not
        if (!path_resolve(x->lcwd, x->target, x->part, sizeof(x->part)))
            why = "path too long";
        else if (card && !is_dir(x, x->part)) {
            err = kind_of(x, x->part, &kind);
            why = err == FS_OK || err == FS_NOENT ? "not a directory" : fs_strerror(err);
        }
        if (why || !card) {
            if (why)
                failed(x, x->target, why);
            shell_job_failed(sh);
            xfer_done(x);
            return;
        }
    }
    run(sh, x, &to, port);
}

static void sftp(shell_t *sh, int argc, char **argv) {
    uint16_t port;
    int i = options(sh, argc, argv, NULL, &port);
    if (i < 0)
        return;
    if (argc - i != 1) {
        usage(sh, "sftp", NULL);
        return;
    }
    size_t n;
    const char *path = "";
    if (!sshc_is_remote(argv[i], &n, &path))
        n = strlen(argv[i]);
    sshc_target_t to;
    const char *why = sshc_target_parse(argv[i], n, &to);
    if (!why && (sh->io->unattended || !shell_has_terminal(sh) || sh->job.chain || sh->job.route ||
                 shell_output_piped(sh)))
        why = "it needs someone at a terminal: use scp";
    if (why) {
        usage(sh, "sftp", why);
        return;
    }
    xfer_t *x = make(sh, "sftp", 0);
    if (!x)
        return;
    x->prompt = true;
    if (!remote_path(x->rcwd, "", path)) {
        usage(sh, "sftp", "path too long");
        xfer_done(x);
        return;
    }
    run(sh, x, &to, port);
}

const shell_cmd_t sftpc_commands[] = {
    {"scp", NULL, scp, NULL, SHELL_PATH | SHELL_GLOB},
    {"sftp", NULL, sftp, NULL, 0},
    {0},
};
