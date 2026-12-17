// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ext4`: phase 1's board measurements (fs/ext4_test_board.h).

#include "fs/ext4_test_board.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/rand.h"
#include "pico/time.h"

#include <ext4.h>
#include <ext4_bcache.h>
#include <ext4_blockdev.h>
#include <ext4_errno.h>

#include "core/heaptag.h"
#include "core/wdog.h"
#include "files/sdfault.h"
#include "fs/ext4_board.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/ext4_shape.h"

#define DEV         "sd"
#define MP          "/e/"
#define STEP_US     20000           // work per job step
#define STEP_ROOM   512             // output room wanted before a step
#define IO_CHUNK    (32 * 1024)     // write and read buffer (SRAM) by default
#define IO_MAX      (256 * 1024)    // `write <MB> <KB>`'s largest
#define LOAD_KEEP   64              // `load` keeps this many finished files
#define FILL_MB     64

// --- state --------------------------------------------------------------------------------------

static struct ext4_blockdev *bd;            // open: the card is ours
static bool mounted;
static bool wb;                             // lwext4's write-back cache, set at mount
static bool big_sram;                       // big blocks forced into SRAM (`set sram`)
static size_t budget = 256 * 1024;
unsigned ext4_cache_blocks = 8;             // lwext4's cache threshold, read at mount

static const char *err_name(int r) {
    switch (r) {
    case EOK: return "ok";
    case EIO: return "EIO";
    case ENOMEM: return "ENOMEM";
    case ENOENT: return "ENOENT";
    case EEXIST: return "EEXIST";
    case ENOSPC: return "ENOSPC";
    case ENOTSUP: return "ENOTSUP";
    case EINVAL: return "EINVAL";
    case ENOTEMPTY: return "ENOTEMPTY";
    default: return "error";
    }
}

// One phase's figures.
typedef struct {
    const char *name;
    uint32_t calls;
    uint32_t errors;
    int first_err;
    uint64_t t0;
    uint64_t longest_us;
    uint64_t bytes;
} phase_t;

static phase_t ph;

static void phase_start(const char *name) {
    memset(&ph, 0, sizeof ph);
    ph.name = name;
    ext4_mem_reset_peak();
    ext4_board_io_reset();
    if (bd && bd->bc)
        bd->bc->max_ref_blocks = bd->bc->ref_blocks;
    ph.t0 = time_us_64();
}

// Times one lwext4 call made at t0 that returned r.
static int timed(uint64_t t0, int r) {
    uint64_t us = time_us_64() - t0;
    ph.calls++;
    if (us > ph.longest_us)
        ph.longest_us = us;
    if (r != EOK && !ph.errors++)
        ph.first_err = r;
    return r;
}
// The clock is read before the call: a statement expression, as argument order is unspecified.
#define TIMED(call) ({ uint64_t t0_ = time_us_64(); int r_ = (call); timed(t0_, r_); })

static void ms(char *out, size_t len, uint64_t us) {
    snprintf(out, len, "%" PRIu64 ".%03" PRIu64, us / 1000, us % 1000);
}

static void phase_end(shell_t *sh, const char *extra) {
    uint64_t total = time_us_64() - ph.t0;
    ext4_mem_stats_t m;
    ext4_mem_stats(&m);
    ext4_board_io_t io;
    ext4_board_io(&io);
    char t[24], l[24];
    ms(t, sizeof t, total);
    ms(l, sizeof l, ph.longest_us);
    // Two calls: shell_printf() cuts a call's output past 255 bytes (#650).
    shell_printf(sh, "%s: %lu calls, %s ms, longest %s ms; mem peak %lu B (big %lu B, "
                 "%lu blocks), cache high %lu; ", ph.name, (unsigned long)ph.calls, t, l,
                 (unsigned long)m.peak, (unsigned long)m.big_peak, (unsigned long)m.blocks_peak,
                 (unsigned long)ext4_board_cache_high(bd));
    shell_printf(sh, "card %lu reads (%" PRIu64 " sectors, longest %lu us), %lu writes (%" PRIu64
                 " sectors, longest %lu us)", (unsigned long)io.reads, io.read_sectors,
                 (unsigned long)io.longest_read_us, (unsigned long)io.writes, io.write_sectors,
                 (unsigned long)io.longest_write_us);
    if (ph.bytes && total)
        shell_printf(sh, "; %" PRIu64 " KB/s", ph.bytes * 1000000 / total / 1024);
    if (io.bounced)
        shell_printf(sh, "; %lu bounced", (unsigned long)io.bounced);
    if (m.refused || m.failed)
        shell_printf(sh, "; allocations refused %lu, failed %lu", (unsigned long)m.refused,
                     (unsigned long)m.failed);
    if (ph.errors)
        shell_printf(sh, "; %lu errors, first %s (%d)", (unsigned long)ph.errors,
                     err_name(ph.first_err), ph.first_err);
    if (extra)
        shell_printf(sh, "; %s", extra);
    shell_printf(sh, "\n");
}

// --- open, format, mount ------------------------------------------------------------------------

static bool open_card(shell_t *sh) {
    if (bd)
        return true;
    char why[96];
    bd = ext4_board_open(why, sizeof why);
    if (!bd) {
        shell_eprintf(sh, "ext4: %s\n", why);
        return false;
    }
    int r = ext4_device_register(bd, DEV);
    if (r != EOK) {
        shell_eprintf(sh, "ext4: register: %s\n", err_name(r));
        ext4_board_close();
        bd = NULL;
        return false;
    }
    return true;
}

static void close_card(void) {
    if (!bd)
        return;
    ext4_device_unregister(DEV);
    ext4_board_close();
    bd = NULL;
}

static void cmd_format(shell_t *sh, const char *arg, const char *arg2) {
    bool small = arg && !strcmp(arg, "1k");
    const char *size = small ? arg2 : arg;
    unsigned long mb = size ? strtoul(size, NULL, 10) : 0;
    if ((size && mb < 64) || (small && arg2 && !mb) || (!small && arg2)) {
        shell_eprintf(sh, "usage: ext4 format [1k] [MB, at least 64]\n");
        shell_job_failed(sh);
        return;
    }
    if (mounted) {
        shell_eprintf(sh, "ext4: mounted: ext4 umount first\n");
        shell_job_failed(sh);
        return;
    }
    if (!open_card(sh)) {
        shell_job_failed(sh);
        return;
    }
    if (mb && !ext4_board_limit((uint64_t)mb << 20)) {
        shell_eprintf(sh, "ext4: the partition is smaller than %lu MB\n", mb);
        close_card();
        shell_job_failed(sh);
        return;
    }
    const ext4_format_params_t *p = small ? &ext4_format_small : &ext4_format_default;
    uint8_t uuid[16];
    for (int i = 0; i < 16; i += 8) {
        uint64_t v = get_rand_64();
        memcpy(uuid + i, &v, 8);
    }
    ext4_mem_big = p->block_size;
    ext4_mem_set_budget(0);                     // format's needs are measured, not limited
    shell_printf(sh, "formatting %" PRIu64 " MB from sector %" PRIu64 " with %lu-byte "
                 "blocks\n", ext4_board_bytes() >> 20, ext4_board_start(),
                 (unsigned long)p->block_size);
    phase_start(small ? "format 1k" : "format 4k");
    TIMED(ext4_format(bd, p, uuid, NULL));
    phase_end(sh, NULL);
    close_card();
    if (ph.errors)
        shell_job_failed(sh);
}

static bool shape_read(void *ctx, uint64_t off, void *buf, size_t len) {
    (void)ctx;
    uint8_t *out = buf;
    static uint8_t sec[512];
    while (len) {
        uint64_t lba = off / 512;
        size_t at = (size_t)(off % 512), n = 512 - at < len ? 512 - at : len;
        if (bd->bdif->bread(bd, sec, ext4_board_start() + lba, 1) != EOK)
            return false;
        memcpy(out, sec + at, n);
        out += n;
        off += n;
        len -= n;
    }
    return true;
}

static void cmd_mount(shell_t *sh) {
    if (mounted) {
        shell_printf(sh, "mounted already\n");
        return;
    }
    if (!open_card(sh)) {
        shell_job_failed(sh);
        return;
    }
    // The shape check (ext4.md §5.5) at either of the two block sizes.
    char why[96] = "";
    const ext4_format_params_t *p = &ext4_format_default;
    ext4_shape_want_t want = ext4_format_want(p, ext4_board_bytes());
    uint64_t t0 = time_us_64();
    ext4_shape_t s = ext4_shape_check(&want, shape_read, NULL, why, sizeof why);
    if (s == EXT4_SHAPE_BLOCK_SIZE) {
        p = &ext4_format_small;
        want = ext4_format_want(p, ext4_board_bytes());
        s = ext4_shape_check(&want, shape_read, NULL, why, sizeof why);
    }
    uint64_t shape_us = time_us_64() - t0;
    if (s != EXT4_SHAPE_OK) {
        shell_eprintf(sh, "ext4: refused: %s\n", why);
        close_card();
        shell_job_failed(sh);
        return;
    }
    uint8_t sb[4];
    bool recover = shape_read(NULL, 1024 + 0x60, sb, 4) && (sb[0] & 0x04);
    ext4_mem_big = p->block_size;
    ext4_mem_set_budget(budget);
    char shape_ms[24];
    ms(shape_ms, sizeof shape_ms, shape_us);
    shell_printf(sh, "shape ok (%lu-byte blocks) in %s ms; needs recovery: %s\n",
                 (unsigned long)p->block_size, shape_ms, recover ? "yes" : "no");

    phase_start("mount");
    int r = TIMED(ext4_mount(DEV, MP, false));
    phase_end(sh, NULL);
    bool mounted_ok = r == EOK;     // a failed mount leaves nothing to let go
    if (r == EOK) {
        phase_start("recover");
        r = TIMED(ext4_recover(MP));
        phase_end(sh, NULL);
    }
    if (r == EOK) {
        phase_start("journal start");
        r = TIMED(ext4_journal_start(MP));
        phase_end(sh, NULL);
        if (r != EOK)
            ext4_umount_drop(MP);
    } else if (mounted_ok) {
        ext4_umount_drop(MP);       // a recovery that failed: nothing more written
    }
    if (r != EOK) {
        shell_eprintf(sh, "ext4: mount failed: %s (%d)\n", err_name(r), r);
        close_card();
        shell_job_failed(sh);
        return;
    }
    if (wb)
        ext4_cache_write_back(MP, true);
    mounted = true;
    struct ext4_mount_stats st;
    if (ext4_mount_point_stats(MP, &st) == EOK)
        shell_printf(sh, "%" PRIu64 " of %" PRIu64 " blocks free, %lu of %lu inodes free, "
                     "%lu groups\n", st.free_blocks_count, st.blocks_count,
                     (unsigned long)st.free_inodes_count, (unsigned long)st.inodes_count,
                     (unsigned long)st.block_group_count);
}

static void cmd_umount(shell_t *sh) {
    if (!mounted) {
        close_card();
        shell_printf(sh, "not mounted\n");
        return;
    }
    phase_start("umount");
    if (wb)
        TIMED(ext4_cache_write_back(MP, false));
    // After an error inside a transaction lwext4 refuses every write (lib/lwext4/SOS-CHANGES.md):
    // the mount is let go without writing, and the next mount's recovery finishes the log.
    bool dropped = bd->write_error || TIMED(ext4_journal_stop(MP)) != EOK;
    if (dropped)
        TIMED(ext4_umount_drop(MP));
    else
        TIMED(ext4_umount(MP));
    phase_end(sh, dropped ? "let go without writing" : NULL);
    mounted = false;
    close_card();
}

// --- the workloads ------------------------------------------------------------------------------

typedef enum { W_FILES, W_WRITE, W_SMALL, W_FILL, W_LOAD, W_VERIFY, W_RAW } work_t;

typedef struct {
    work_t kind;
    int stage;
    uint32_t n, i;
    uint64_t size, done;            // bytes: the file's, and written or read so far
    uint32_t seq;                   // load: the next file's number
    uint32_t checked, damaged, swept;
    bool file_open, dir_open;
    ext4_file f;
    ext4_dir d;
    char path[64], path2[64];
    size_t chunk;                   // bytes in buf: each write or read call
    uint8_t buf[];
} job_t;

// Content: a word stream from a file's number, so any finished file can be checked whole.
static uint32_t word_at(uint32_t seed, uint64_t word) {
    uint32_t x = seed * 2654435761u ^ (uint32_t)word * 2246822519u ^ (uint32_t)(word >> 32);
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return x;
}

static void fill(uint8_t *buf, size_t n, uint32_t seed, uint64_t off) {
    for (size_t k = 0; k < n; k += 4) {
        uint32_t w = word_at(seed, (off + k) / 4);
        memcpy(buf + k, &w, n - k < 4 ? n - k : 4);
    }
}

static uint64_t load_size(uint32_t seq) {
    return (uint64_t)(seq * 7919u % 64 + 1) * 1024 + seq % 1000;
}

static void close_file(job_t *j) {
    if (j->file_open) {
        ext4_fclose(&j->f);
        j->file_open = false;
    }
}

static bool job_done(shell_t *sh, job_t *j, bool failed) {
    close_file(j);
    if (j->dir_open)
        ext4_dir_close(&j->d);
    if (failed)
        shell_job_failed(sh);
    heap_release(HEAP_FILES, j);
    return false;
}

// Writes the next chunk of j->path's file (open), j->size bytes in all with seed. True when the
// file is whole and closed.
static bool write_chunk(job_t *j, uint32_t seed) {
    uint64_t left = j->size - j->done;
    size_t n = left < j->chunk ? (size_t)left : j->chunk;
    fill(j->buf, n, seed, j->done);
    size_t w = 0;
    if (TIMED(ext4_fwrite(&j->f, j->buf, n, &w)) != EOK || w != n) {
        j->done = j->size;
    } else {
        j->done += n;
        ph.bytes += n;
    }
    if (j->done < j->size)
        return false;
    j->file_open = false;
    TIMED(ext4_fclose(&j->f));
    return true;
}

// Reads and checks the next chunk; true when the file is read whole (closed), with *bad set on
// a mismatch or an error.
static bool read_chunk(job_t *j, uint32_t seed, bool *bad) {
    uint64_t left = j->size - j->done;
    size_t n = left < j->chunk ? (size_t)left : j->chunk, got = 0;
    if (TIMED(ext4_fread(&j->f, j->buf, n, &got)) != EOK || got != n) {
        *bad = true;
        j->done = j->size;
    } else {
        for (size_t k = 0; k < n && !*bad; k += 4) {
            uint32_t w = word_at(seed, (j->done + k) / 4);
            if (memcmp(j->buf + k, &w, n - k < 4 ? n - k : 4))
                *bad = true;
        }
        j->done += n;
        ph.bytes += n;
    }
    if (j->done < j->size && !*bad)
        return false;
    j->file_open = false;
    TIMED(ext4_fclose(&j->f));
    return true;
}

// `files`: stage 0 mkdir, 1 create, 2 stat, 3 rename, 4 list, 5 remove, 6 rmdir.
static bool files_step(shell_t *sh, job_t *j) {
    static const char *names[] = {"mkdir", "create", "stat", "rename", "list", "remove", "rmdir"};
    static struct ext4_inode inode;
    char line[48];
    if (j->i == 0 && j->stage < 7 && ph.name != names[j->stage])
        phase_start(names[j->stage]);
    switch (j->stage) {
    case 0:
        snprintf(j->path, sizeof j->path, MP "t%lu", (unsigned long)j->n);
        TIMED(ext4_dir_mk(j->path));
        break;
    case 1:
        snprintf(j->path2, sizeof j->path2, MP "t%lu/f%06lu", (unsigned long)j->n,
                 (unsigned long)j->i);
        if (TIMED(ext4_fopen(&j->f, j->path2, "wb")) == EOK)
            TIMED(ext4_fclose(&j->f));
        break;
    case 2: {
        uint32_t ino;
        snprintf(j->path2, sizeof j->path2, MP "t%lu/f%06lu", (unsigned long)j->n,
                 (unsigned long)((j->i * 7919u) % j->n));
        TIMED(ext4_raw_inode_fill(j->path2, &ino, &inode));
        break;
    }
    case 3: {
        char to[64];
        snprintf(j->path2, sizeof j->path2, MP "t%lu/f%06lu", (unsigned long)j->n,
                 (unsigned long)j->i);
        snprintf(to, sizeof to, MP "t%lu/renamed-%06lu", (unsigned long)j->n,
                 (unsigned long)j->i);
        TIMED(ext4_frename(j->path2, to));
        break;
    }
    case 4:
        if (j->i == 0) {
            j->i = 1;
            if (TIMED(ext4_dir_open(&j->d, j->path)) != EOK) {
                phase_end(sh, NULL);
                j->stage++;
                j->i = 0;
                return true;
            }
            j->dir_open = true;
        }
        {
            uint64_t t0 = time_us_64();
            const ext4_direntry *e = ext4_dir_entry_next(&j->d);
            timed(t0, EOK);
            if (!e) {
                ext4_dir_close(&j->d);
                j->dir_open = false;
                snprintf(line, sizeof line, "%lu entries", (unsigned long)j->done);
                phase_end(sh, line);
                j->stage++;
                j->i = 0;
                j->done = 0;
                return true;
            }
            j->done++;
        }
        return true;                        // until the listing ends
    case 5:
        snprintf(j->path2, sizeof j->path2, MP "t%lu/renamed-%06lu", (unsigned long)j->n,
                 (unsigned long)j->i);
        TIMED(ext4_fremove(j->path2));
        break;
    case 6:
        TIMED(ext4_dir_rm(j->path));
        break;
    }
    bool single = j->stage == 0 || j->stage == 6;
    if (single || ++j->i >= j->n) {
        snprintf(line, sizeof line, "%lu entries", (unsigned long)j->n);
        phase_end(sh, single ? NULL : line);
        j->stage++;
        j->i = 0;
    }
    return j->stage < 7;
}

// `write`: stage 0 write, 1 read, 2 remove.
static bool write_step(shell_t *sh, job_t *j) {
    switch (j->stage) {
    case 0:
        if (!j->file_open) {
            phase_start("write");
            snprintf(j->path, sizeof j->path, MP "big");
            if (TIMED(ext4_fopen(&j->f, j->path, "wb")) != EOK) {
                phase_end(sh, NULL);
                return false;
            }
            j->file_open = true;
            j->done = 0;
        }
        if (!write_chunk(j, 1))
            return true;
        TIMED(ext4_cache_flush(MP));
        phase_end(sh, NULL);
        j->stage++;
        return true;
    case 1:
        if (!j->file_open) {
            phase_start("read");
            if (TIMED(ext4_fopen(&j->f, j->path, "rb")) != EOK) {
                phase_end(sh, NULL);
                return false;
            }
            j->file_open = true;
            j->done = 0;
        }
        {
            bool bad = false;
            if (!read_chunk(j, 1, &bad))
                return true;
            phase_end(sh, bad ? "CONTENT DIFFERS" : "content ok");
        }
        j->stage++;
        return true;
    default:
        phase_start("remove");
        TIMED(ext4_fremove(j->path));
        phase_end(sh, NULL);
        return false;
    }
}

// `small`: stage 0 mkdir, 1 write n files of 4 KB, 2 remove them, 3 rmdir.
static bool small_step(shell_t *sh, job_t *j) {
    char line[48];
    switch (j->stage) {
    case 0:
        phase_start("small write");
        TIMED(ext4_dir_mk(MP "s"));
        j->stage++;
        return true;
    case 1:
        if (j->i < j->n) {
            snprintf(j->path, sizeof j->path, MP "s/f%06lu", (unsigned long)j->i);
            if (TIMED(ext4_fopen(&j->f, j->path, "wb")) == EOK) {
                j->file_open = true;
                j->size = 4096;
                j->done = 0;
                write_chunk(j, j->i);
            }
            j->i++;
            return true;
        }
        snprintf(line, sizeof line, "%lu files", (unsigned long)j->n);
        phase_end(sh, line);
        phase_start("small remove");
        j->stage++;
        j->i = 0;
        return true;
    case 2:
        if (j->i < j->n) {
            snprintf(j->path, sizeof j->path, MP "s/f%06lu", (unsigned long)j->i);
            TIMED(ext4_fremove(j->path));
            j->i++;
            return true;
        }
        TIMED(ext4_dir_rm(MP "s"));
        snprintf(line, sizeof line, "%lu files", (unsigned long)j->n);
        phase_end(sh, line);
        return false;
    }
    return false;
}

// `fill`: 64 MB files until the card is that full.
// `raw`: the partition's first j->size bytes read in IO_CHUNK pieces through the block device
// (stage 0), then each piece read and written back unchanged (stage 1): the card path's own
// speed, without lwext4. The write rate is from the time inside the writes only.
static bool raw_step(shell_t *sh, job_t *j) {
    uint32_t n = IO_CHUNK / 512;
    uint64_t lba = ext4_board_start() + j->done / 512;
    if (j->done == 0)
        phase_start(j->stage ? "raw rewrite" : "raw read");
    int r = TIMED(bd->bdif->bread(bd, j->buf, lba, n));
    if (r == EOK && j->stage)
        r = TIMED(bd->bdif->bwrite(bd, j->buf, lba, n));
    j->done += IO_CHUNK;
    ph.bytes += IO_CHUNK;
    if (r != EOK || j->done >= j->size) {
        char line[64] = "";
        ext4_board_io_t io;
        ext4_board_io(&io);
        if (j->stage && io.write_us)
            snprintf(line, sizeof line, "writes alone %" PRIu64 " KB/s",
                     io.write_sectors * 512 * 1000000 / io.write_us / 1024);
        phase_end(sh, line[0] ? line : NULL);
        if (r != EOK || j->stage++)
            return false;
        j->done = 0;
    }
    return true;
}

static bool fill_step(shell_t *sh, job_t *j) {
    if (ph.errors) {
        close_file(j);
        phase_end(sh, NULL);
        return false;
    }
    if (!j->file_open) {
        struct ext4_mount_stats st;
        if (ext4_mount_point_stats(MP, &st) != EOK || !st.blocks_count)
            return false;
        uint64_t used = st.blocks_count - st.free_blocks_count;
        if (used * 100 >= st.blocks_count * j->n) {
            char line[64];
            snprintf(line, sizeof line, "%" PRIu64 " of %" PRIu64 " blocks used", used,
                     st.blocks_count);
            phase_end(sh, line);
            return false;
        }
        uint64_t room = (st.blocks_count * j->n / 100 - used) * st.block_size;
        snprintf(j->path, sizeof j->path, MP "fill%04lu", (unsigned long)j->i++);
        if (TIMED(ext4_fopen(&j->f, j->path, "wb")) != EOK) {
            phase_end(sh, NULL);
            return false;
        }
        j->file_open = true;
        j->size = room < (uint64_t)FILL_MB << 20 ? room : (uint64_t)FILL_MB << 20;
        j->done = 0;
    }
    write_chunk(j, j->i);
    return true;
}

// `load`: a file written to <n>.tmp, flushed, renamed to <n>; the oldest past LOAD_KEEP removed.
static bool load_step(shell_t *sh, job_t *j) {
    (void)sh;
    if (!j->file_open) {
        if (j->seq >= LOAD_KEEP) {
            snprintf(j->path, sizeof j->path, MP "load/%08lu",
                     (unsigned long)(j->seq - LOAD_KEEP));
            TIMED(ext4_fremove(j->path));
        }
        snprintf(j->path, sizeof j->path, MP "load/%08lu.tmp", (unsigned long)j->seq);
        if (TIMED(ext4_fopen(&j->f, j->path, "wb")) != EOK)
            return false;
        j->file_open = true;
        j->size = load_size(j->seq);
        j->done = 0;
    }
    if (!write_chunk(j, j->seq))
        return true;
    TIMED(ext4_cache_flush(MP));
    snprintf(j->path2, sizeof j->path2, MP "load/%08lu", (unsigned long)j->seq);
    TIMED(ext4_frename(j->path, j->path2));
    TIMED(ext4_cache_flush(MP));
    j->seq++;
    if (j->seq % 50 == 0) {
        phase_end(sh, NULL);
        phase_start("load");
    }
    return true;
}

// `verify`: stage 0 list (find the highest number), 1 check each finished file, sweep .tmp.
static bool verify_step(shell_t *sh, job_t *j) {
    if (j->stage == 0) {
        if (!j->i++) {
            phase_start("verify");
            if (TIMED(ext4_dir_open(&j->d, MP "load")) != EOK) {
                phase_end(sh, "no load directory");
                return false;
            }
            j->dir_open = true;
        }
        const ext4_direntry *e = ext4_dir_entry_next(&j->d);
        if (!e) {
            ext4_dir_close(&j->d);
            j->dir_open = false;
            j->stage = 1;
            j->i = j->seq > LOAD_KEEP + 1 ? j->seq - LOAD_KEEP - 1 : 0;   // the oldest kept
            return true;
        }
        char name[32];
        size_t len = e->name_length < sizeof name - 1 ? e->name_length : sizeof name - 1;
        memcpy(name, e->name, len);
        name[len] = '\0';
        if (name[0] < '0' || name[0] > '9')
            return true;
        uint32_t seq = (uint32_t)strtoul(name, NULL, 10);
        if (seq + 1 > j->seq)
            j->seq = seq + 1;
        return true;
    }
    if (j->i >= j->seq) {
        char line[96];
        snprintf(line, sizeof line, "%lu files checked, %lu DAMAGED, %lu temporaries removed; "
                 "next %lu", (unsigned long)j->checked, (unsigned long)j->damaged,
                 (unsigned long)j->swept, (unsigned long)j->seq);
        phase_end(sh, line);
        return false;
    }
    if (!j->file_open) {
        snprintf(j->path, sizeof j->path, MP "load/%08lu.tmp", (unsigned long)j->i);
        if (ext4_inode_exist(j->path, EXT4_DE_REG_FILE) == EOK &&
            TIMED(ext4_fremove(j->path)) == EOK)
            j->swept++;
        snprintf(j->path, sizeof j->path, MP "load/%08lu", (unsigned long)j->i);
        if (ext4_inode_exist(j->path, EXT4_DE_REG_FILE) != EOK) {
            j->i++;
            return true;
        }
        if (TIMED(ext4_fopen(&j->f, j->path, "rb")) != EOK) {
            j->damaged++;
            shell_printf(sh, "ext4 verify: %s: can't open\n", j->path);
            j->i++;
            return true;
        }
        j->file_open = true;
        j->size = load_size(j->i);
        j->done = 0;
        if (ext4_fsize(&j->f) != j->size) {
            shell_printf(sh, "ext4 verify: %s: %" PRIu64 " bytes, want %" PRIu64 "\n", j->path,
                         ext4_fsize(&j->f), j->size);
            close_file(j);
            j->damaged++;
            j->i++;
            return true;
        }
    }
    bool bad = false;
    if (!read_chunk(j, j->i, &bad))
        return true;
    j->checked++;
    if (bad) {
        j->damaged++;
        shell_printf(sh, "ext4 verify: %s: content differs\n", j->path);
    }
    j->i++;
    return true;
}

static bool work_job(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (cancel) {
        if (j->kind == W_LOAD || j->kind == W_FILL)
            phase_end(sh, "stopped");
        else
            shell_eprintf(sh, "ext4: stopped by hand\n");
        return job_done(sh, j, false);
    }
    if (!shell_job_room(sh, STEP_ROOM))
        return true;
    uint64_t t0 = time_us_64();
    bool more = true;
    while (more && time_us_64() - t0 < STEP_US) {
        switch (j->kind) {
        case W_FILES: more = files_step(sh, j); break;
        case W_WRITE: more = write_step(sh, j); break;
        case W_SMALL: more = small_step(sh, j); break;
        case W_FILL: more = fill_step(sh, j); break;
        case W_LOAD: more = load_step(sh, j); break;
        case W_VERIFY: more = verify_step(sh, j); break;
        case W_RAW: more = raw_step(sh, j); break;
        }
    }
    wdog_feed();
    return more ? true : job_done(sh, j, ph.errors != 0 || j->damaged != 0);
}

static void start(shell_t *sh, work_t kind, uint32_t n, uint64_t size, size_t chunk) {
    if (!mounted) {
        shell_eprintf(sh, "ext4: not mounted: ext4 mount first\n");
        shell_job_failed(sh);
        return;
    }
    job_t *j = heap_zalloc_in(HEAP_FILES, HEAP_FAST, sizeof *j + chunk);
    if (!j) {
        shell_eprintf(sh, "ext4: no memory\n");
        shell_job_failed(sh);
        return;
    }
    j->kind = kind;
    j->n = n;
    j->size = size;
    j->chunk = chunk;
    if (kind == W_FILL)
        phase_start("fill");
    if (kind == W_LOAD) {
        ext4_dir_mk(MP "load");                 // there already, after the first run
        // Numbers go on from the highest finished file, which `verify` printed as "next".
        j->seq = n;
        phase_start("load");
    }
    shell_run_job(sh, work_job, j);
}

// --- the command --------------------------------------------------------------------------------

static void status(shell_t *sh) {
    ext4_mem_stats_t m;
    ext4_mem_stats(&m);
    shell_printf(sh, "card %s, %s; cache %u blocks, write-back %s, big blocks %s, "
                 "budget %lu KB; allocator holds %lu B in %lu blocks\n", bd ? "open" : "closed",
                 mounted ? "mounted" : "not mounted", ext4_cache_blocks, wb ? "on" : "off",
                 big_sram || !heap_pool_ready(HEAP_POOL_PSRAM) ? "SRAM" : "PSRAM",
                 (unsigned long)(budget / 1024),
                 (unsigned long)m.now, (unsigned long)m.blocks);
}

static bool on_off(const char *w, bool *out) {
    if (w && !strcmp(w, "on"))
        return *out = true, true;
    if (w && !strcmp(w, "off"))
        return *out = false, true;
    return false;
}

static void usage(shell_t *sh) {
    shell_eprintf(sh, "usage: ext4 [format [1k] [MB] | mount | umount | files <n> | write <MB> [KB] | "
                  "small <n> | fill <percent> | load [next [reset-at]] | verify | raw <MB>]\n");
    shell_eprintf(sh, "       ext4 set budget <KB> | cache <blocks> | wb on|off | sram on|off\n");
    shell_job_failed(sh);
}

void ext4_command(shell_t *sh, char *args) {
    if (!shell_require_root(sh))            // the word is SHELL_ROOT too (shell_dispatch()): two layers
        return;
    char *save = NULL;
    char *w1 = args ? strtok_r(args, " ", &save) : NULL;
    char *w2 = w1 ? strtok_r(NULL, " ", &save) : NULL;
    char *w3 = w2 ? strtok_r(NULL, " ", &save) : NULL;
    unsigned long n = w2 ? strtoul(w2, NULL, 10) : 0;
    if (!w1) {
        status(sh);
    } else if (!strcmp(w1, "format")) {
        cmd_format(sh, w2, w3);
    } else if (!strcmp(w1, "mount") && !w2) {
        cmd_mount(sh);
    } else if (!strcmp(w1, "umount") && !w2) {
        cmd_umount(sh);
    } else if (!strcmp(w1, "files") && n > 0 && n <= 100000) {
        start(sh, W_FILES, (uint32_t)n, 0, IO_CHUNK);
    } else if (!strcmp(w1, "write") && n > 0 && n <= 4096) {
        unsigned long kb = w3 ? strtoul(w3, NULL, 10) : IO_CHUNK / 1024;
        if (kb < 1 || kb > IO_MAX / 1024) {
            usage(sh);
            return;
        }
        start(sh, W_WRITE, 0, (uint64_t)n << 20, kb * 1024);
    } else if (!strcmp(w1, "small") && n > 0 && n <= 100000) {
        start(sh, W_SMALL, (uint32_t)n, 0, IO_CHUNK);
    } else if (!strcmp(w1, "fill") && n > 0 && n <= 100) {
        start(sh, W_FILL, (uint32_t)n, 0, IO_CHUNK);
    } else if (!strcmp(w1, "load")) {
        // E7: with a second number, the board resets before that card write from now (the
        // `sd fault reboot` hook, which `sd` refuses while this command holds the card).
        unsigned long at = w3 ? strtoul(w3, NULL, 10) : 0;
        if (w3 && !sdfault_arm(SDFAULT_REBOOT, (uint32_t)at)) {
            usage(sh);
            return;
        }
        start(sh, W_LOAD, (uint32_t)n, 0, IO_CHUNK);
    } else if (!strcmp(w1, "raw") && n > 0 && n <= 1024 &&
               ((uint64_t)n << 20) <= ext4_board_bytes()) {
        start(sh, W_RAW, 0, (uint64_t)n << 20, IO_CHUNK);
    } else if (!strcmp(w1, "verify") && !w2) {
        start(sh, W_VERIFY, 0, 0, IO_CHUNK);
    } else if (!strcmp(w1, "set") && w2 && !strcmp(w2, "budget") && w3) {
        budget = strtoul(w3, NULL, 10) * 1024;
        ext4_mem_set_budget(budget);
        status(sh);
    } else if (!strcmp(w1, "set") && w2 && !strcmp(w2, "wb") && on_off(w3, &wb)) {
        if (mounted)
            ext4_cache_write_back(MP, wb);
        status(sh);
    } else if (!strcmp(w1, "set") && w2 && !strcmp(w2, "cache") && w3 && !mounted &&
               strtoul(w3, NULL, 10) >= 4 && strtoul(w3, NULL, 10) <= 1024) {
        ext4_cache_blocks = (unsigned)strtoul(w3, NULL, 10);
        status(sh);
    } else if (!strcmp(w1, "set") && w2 && !strcmp(w2, "sram")) {
        bool sram;
        if (!on_off(w3, &sram)) {
            usage(sh);
            return;
        }
        big_sram = sram;
        ext4_board_big_in_sram(sram);
        status(sh);
    } else {
        usage(sh);
    }
}
