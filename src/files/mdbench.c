// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mdbench`, test builds only (SOS_TEST_COMMANDS): email phase 0 (docs/design/email.md §7,
// §9.2). Times what one Maildir folder of many messages costs on this card: each message is
// created in <dir>/tmp, written, closed, moved to <dir>/cur, then renamed for a flag change
// (";2," -> ";2,S"); then cur/ is listed, names are looked up, and everything is deleted.
// tests/maildir_bench.c counts the card sectors of the same steps on the host, for FAT32 and
// exFAT; the two together give the time per sector and so the format the card doesn't have.
//
// A shell job: each step does operations for up to STEP_US, then returns. One FatFs call can't
// be split, so a call that takes longer than STOP_US stops the run before the folder grows
// further and a call comes near the 8 s watchdog.

#include "files/mdbench.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/time.h"

#include "ff.h"

#include "core/heaptag.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"

#define PATH_LEN  256u             // FatFs long names are up to 255 characters
#define STEP_US   50000u            // work per main-loop pass
#define STOP_US   3000000u          // one FatFs call this slow ends the run
#define BUCKET    500u              // ops averaged together; progress every BUCKET messages
#define MAX_COUNT 20000u
#define MAX_SIZE  65536u

typedef enum { P_DELIVER, P_FLAG, P_LIST, P_STAT, P_DELETE, P_RMDIR, P_DONE } phase_id_t;

typedef struct {
    const char *name;
    uint32_t n;
    uint64_t total_us, first_us, last_us, bucket_us;
    uint32_t max_us;
} phase_t;

#define DIR_MAX   (PATH_LEN - 64u) // room after it for "/cur/" and a message name

typedef struct {
    char dir[DIR_MAX];
    unsigned count, size, looks;
    phase_id_t phase;
    unsigned i;
    bool clean_only;                // `mdbench clean`: delete what is there, no timing report
    bool stopped;                   // a call was too slow, or FatFs failed: clean up and report
    DIR d;
    bool d_open;
    unsigned listed;
    phase_t create, move, flag, list, stat, del;
    char a[PATH_LEN], b[PATH_LEN];
    uint8_t data[512];
} mdbench_t;

static void msg_name(const mdbench_t *m, char *out, const char *sub, unsigned i,
                     const char *flags) {
    snprintf(out, PATH_LEN, "%s/%s/%u.M%06uP0.U%u.sos;2,%s", m->dir, sub, 1764400000u + i, i,
             i + 1, flags);
}

// One op of phase p took `us`; i of total.
static void note(phase_t *p, uint64_t us, unsigned i, unsigned total) {
    p->n++;
    p->total_us += us;
    p->bucket_us += us;
    if (i < BUCKET)
        p->first_us += us;
    if (i + BUCKET >= total)
        p->last_us += us;
    if (us > p->max_us)
        p->max_us = (uint32_t)us;
}

static void report(shell_t *sh, const phase_t *p, unsigned total) {
    if (!p->n)
        return;
    unsigned b = total < BUCKET ? total : BUCKET;
    shell_printf(sh, "  %-7s %5u ops %8.1f s  ms/op %7.2f (first %u: %7.2f, last %u: %7.2f, "
                     "max %7.1f)\n",
                 p->name, (unsigned)p->n, (double)p->total_us / 1e6,
                 (double)p->total_us / 1e3 / p->n, b, (double)p->first_us / 1e3 / b, b,
                 (double)p->last_us / 1e3 / b, (double)p->max_us / 1e3);
}

static bool too_slow(shell_t *sh, mdbench_t *m, const char *what, uint64_t us) {
    if (us < STOP_US)
        return false;
    shell_printf(sh, "mdbench: one %s took %.1f s at message %u: stopping before a call nears "
                     "the watchdog\n", what, (double)us / 1e6, m->i);
    m->stopped = true;
    return true;
}

static bool failed(shell_t *sh, mdbench_t *m, const char *what, const char *path, FRESULT fr) {
    shell_printf(sh, "mdbench: %s %s: %s\n", what, path, files_error(fr));
    m->stopped = true;
    return true;
}

// Deliver message i: create, write, close in tmp/, then move to cur/.
static bool deliver(shell_t *sh, mdbench_t *m) {
    FIL f;
    UINT bw;
    msg_name(m, m->a, "tmp", m->i, "");
    uint64_t t0 = time_us_64();
    FRESULT fr = f_open(&f, m->a, FA_CREATE_NEW | FA_WRITE);
    if (fr != FR_OK)
        return failed(sh, m, "create", m->a, fr);
    for (unsigned left = m->size; left && fr == FR_OK; left -= bw) {
        UINT n = left < sizeof(m->data) ? left : sizeof(m->data);
        fr = f_write(&f, m->data, n, &bw);
        if (fr == FR_OK && bw != n)
            fr = FR_DENIED;                         // card full
    }
    FRESULT fc = f_close(&f);
    if (fr == FR_OK)
        fr = fc;
    if (fr != FR_OK)
        return failed(sh, m, "write", m->a, fr);
    uint64_t t1 = time_us_64();
    note(&m->create, t1 - t0, m->i, m->count);
    msg_name(m, m->b, "cur", m->i, "");
    fr = f_rename(m->a, m->b);
    uint64_t t2 = time_us_64();
    if (fr != FR_OK)
        return failed(sh, m, "move", m->a, fr);
    note(&m->move, t2 - t1, m->i, m->count);
    return too_slow(sh, m, "create", t1 - t0) || too_slow(sh, m, "move", t2 - t1);
}

static void progress(shell_t *sh, mdbench_t *m) {
    unsigned done = m->i + 1;
    if (done % BUCKET && done != m->count)
        return;
    unsigned n = done % BUCKET ? done % BUCKET : BUCKET;
    shell_printf(sh, "  %5u in cur/: last %u create %.2f ms, move %.2f ms\n", done, n,
                 (double)m->create.bucket_us / 1e3 / n, (double)m->move.bucket_us / 1e3 / n);
    m->create.bucket_us = m->move.bucket_us = 0;
}

// Remove every file in `sub` (clean-up after a stop, and `mdbench clean`): one per call;
// false when the directory is empty or unreadable.
static bool remove_one(mdbench_t *m, const char *sub) {
    char dir[PATH_LEN];
    FILINFO fi;
    DIR d;
    snprintf(dir, sizeof(dir), "%s/%s", m->dir, sub);
    if (f_opendir(&d, dir) != FR_OK)
        return false;
    FRESULT fr = f_readdir(&d, &fi);
    f_closedir(&d);
    if (fr != FR_OK || !fi.fname[0])
        return false;
    if (!path_join(dir, fi.fname, m->a, PATH_LEN))
        return false;
    return f_unlink(m->a) == FR_OK;
}

static void finish(shell_t *sh, mdbench_t *m) {
    if (m->d_open)
        f_closedir(&m->d);
    if (!m->clean_only) {
        shell_printf(sh, "mdbench: %u messages of %u bytes in %s%s\n", m->count, m->size, m->dir,
                     m->stopped ? " (stopped early: figures cover what ran)" : "");
        report(sh, &m->create, m->count);
        report(sh, &m->move, m->count);
        report(sh, &m->flag, m->count);
        report(sh, &m->stat, m->looks);
        report(sh, &m->del, m->count);
        if (m->list.n)
            shell_printf(sh, "  list    %u entries in %.2f s\n", m->listed,
                         (double)m->list.total_us / 1e6);
    }
    files_release();
    bigjob_end();
    heap_release(HEAP_FILES, m);
}

static bool step(shell_t *sh, void *arg, bool cancel) {
    mdbench_t *m = arg;
    if (cancel) {
        shell_printf(sh, "mdbench: cancelled; `mdbench clean %s` removes what's left\n", m->dir);
        m->clean_only = true;
        finish(sh, m);
        return false;
    }
    if (m->stopped && m->phase < P_DELETE)
        m->phase = P_DELETE;                        // clean up whatever is there
    uint64_t start = time_us_64();
    while (time_us_64() - start < STEP_US) {
        switch (m->phase) {
        case P_DELIVER:
            if (m->i >= m->count) {
                m->phase = P_FLAG;
                m->i = 0;
                break;
            }
            if (deliver(sh, m))
                return true;
            progress(sh, m);
            m->i++;
            break;
        case P_FLAG: {
            if (m->i >= m->count) {
                m->phase = P_LIST;
                break;
            }
            msg_name(m, m->a, "cur", m->i, "");
            msg_name(m, m->b, "cur", m->i, "S");
            uint64_t t0 = time_us_64();
            FRESULT fr = f_rename(m->a, m->b);
            uint64_t us = time_us_64() - t0;
            if (fr != FR_OK) {
                failed(sh, m, "flag", m->a, fr);
                return true;
            }
            note(&m->flag, us, m->i, m->count);
            if (too_slow(sh, m, "flag rename", us))
                return true;
            m->i++;
            break;
        }
        case P_LIST: {
            FILINFO fi;
            uint64_t t0 = time_us_64();
            if (!m->d_open) {
                snprintf(m->a, PATH_LEN, "%s/cur", m->dir);
                FRESULT fr = f_opendir(&m->d, m->a);
                if (fr != FR_OK) {
                    failed(sh, m, "list", m->a, fr);
                    return true;
                }
                m->d_open = true;
            }
            FRESULT fr = f_readdir(&m->d, &fi);
            m->list.total_us += time_us_64() - t0;
            if (fr != FR_OK || !fi.fname[0]) {
                f_closedir(&m->d);
                m->d_open = false;
                m->list.n = 1;
                m->phase = P_STAT;
                m->i = 0;
                break;
            }
            m->listed++;
            break;
        }
        case P_STAT: {
            if (m->i >= m->looks) {
                m->phase = P_DELETE;
                m->i = 0;
                break;
            }
            FILINFO fi;
            msg_name(m, m->a, "cur", (unsigned)((uint64_t)m->i * m->count / m->looks), "S");
            uint64_t t0 = time_us_64();
            FRESULT fr = f_stat(m->a, &fi);
            uint64_t us = time_us_64() - t0;
            if (fr != FR_OK) {
                failed(sh, m, "stat", m->a, fr);
                return true;
            }
            note(&m->stat, us, m->i, m->looks);
            m->i++;
            break;
        }
        case P_DELETE:
            if (m->stopped || m->clean_only) {
                // Whatever is there, in directory order (no timing).
                if (remove_one(m, "tmp") || remove_one(m, "cur"))
                    break;
                m->phase = P_RMDIR;
                break;
            }
            if (m->i >= m->count) {
                m->phase = P_RMDIR;
                break;
            }
            {
                msg_name(m, m->a, "cur", m->i, "S");
                uint64_t t0 = time_us_64();
                FRESULT fr = f_unlink(m->a);
                uint64_t us = time_us_64() - t0;
                if (fr != FR_OK) {
                    failed(sh, m, "delete", m->a, fr);
                    return true;
                }
                note(&m->del, us, m->i, m->count);
                m->i++;
            }
            break;
        case P_RMDIR:
            snprintf(m->a, PATH_LEN, "%s/tmp", m->dir);
            f_unlink(m->a);
            snprintf(m->a, PATH_LEN, "%s/cur", m->dir);
            f_unlink(m->a);
            if (f_unlink(m->dir) != FR_OK)
                shell_printf(sh, "mdbench: %s not removed (not empty?)\n", m->dir);
            m->phase = P_DONE;
            break;
        case P_DONE:
            finish(sh, m);
            return false;
        }
    }
    return true;
}

void mdbench_command(shell_t *sh, int argc, char **argv) {
    static const char usage[] = "usage: mdbench <new dir> [count [size]] | mdbench clean <dir>\n";
    bool clean = argc == 3 && !strcmp(argv[1], "clean");
    if (argc < 2 || argc > 4 || (!clean && !strcmp(argv[1], "clean"))) {
        shell_printf(sh, usage);
        return;
    }
    const char *arg = clean ? argv[2] : argv[1];
    unsigned count = !clean && argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 5000;
    unsigned size = !clean && argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : 4096;
    if (!clean && (!count || count > MAX_COUNT || size > MAX_SIZE)) {
        shell_printf(sh, "mdbench: count 1-%u, size up to %u\n", MAX_COUNT, MAX_SIZE);
        return;
    }
    const char *other = bigjob_try_begin("mdbench");
    if (other) {
        shell_printf(sh, BIGJOB_BUSY_FMT, other);
        return;
    }
    mdbench_t *m = heap_zalloc(HEAP_FILES, sizeof(*m));
    if (!m) {
        bigjob_end();
        shell_printf(sh, "mdbench: out of memory\n");
        return;
    }
    if (!path_resolve(sh->cwd, arg, m->dir, sizeof(m->dir)) || !sdcard_mount(sh) || !files_write_allowed(sh, m->dir) || !strcmp(m->dir, "/")) {
        shell_printf(sh, "mdbench: %s: not usable\n", arg);
        bigjob_end();
        heap_release(HEAP_FILES, m);
        return;
    }
    files_hold();
    m->count = count;
    m->size = size;
    m->looks = count < BUCKET ? count : BUCKET;
    m->create.name = "create";
    m->move.name = "move";
    m->flag.name = "flag";
    m->stat.name = "stat";
    m->del.name = "delete";
    memset(m->data, 'x', sizeof(m->data));
    if (clean) {
        m->clean_only = true;
        m->phase = P_DELETE;
        shell_run_job(sh, step, m);
        return;
    }
    FRESULT fr = f_mkdir(m->dir);
    if (fr == FR_OK) {
        snprintf(m->a, PATH_LEN, "%s/tmp", m->dir);
        fr = f_mkdir(m->a);
    }
    if (fr == FR_OK) {
        snprintf(m->a, PATH_LEN, "%s/cur", m->dir);
        fr = f_mkdir(m->a);
    }
    if (fr != FR_OK) {
        shell_printf(sh, "mdbench: %s: %s (it must be a new directory)\n", arg, files_error(fr));
        files_release();
        bigjob_end();
        heap_release(HEAP_FILES, m);
        return;
    }
    shell_printf(sh, "mdbench: %u messages of %u bytes into %s (Ctrl-C stops)\n", count, size,
                 m->dir);
    shell_run_job(sh, step, m);
}
