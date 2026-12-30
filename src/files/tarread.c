// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A tar archive read for a shell job: tarread.h, docs/design/archives.md §6.

#include "files/tarread.h"

#include <stdio.h>
#include <string.h>

#include "core/heap.h"

static tarread_event_t fail(tarread_t *r, const char *why) {
    r->error = why;
    return TARREAD_FAILED;
}

static tarread_event_t bad_header(tarread_t *r) {
    if (!strcmp(r->tar.error, "bad header") || !strcmp(r->tar.error, "bad pax header"))
        snprintf(r->bad, sizeof(r->bad), "%s at %llu", r->tar.error,
                 (unsigned long long)r->tar.error_at);
    else
        snprintf(r->bad, sizeof(r->bad), "%s", r->tar.error);
    return fail(r, r->bad);
}

static bool gzipped(const uint8_t *b, size_t n) {
    return n >= 2 && b[0] == 0x1f && b[1] == 0x8b;
}

// From a pipe: read until the first two bytes are in (or the input ends) to know whether the
// archive is gzipped, which a file's start tells before the job (tarread_open()). The heap for the
// decoder was checked at the start against the worst case, but not kept: if it has gone since,
// that is a failure here, before anything was created (binary-pipes.md §2).
static tarread_event_t sniff(shell_t *sh, tarread_t *r) {
    while (r->in_len < 2) {
        int n = shell_read_in(sh, r->in_buf + r->in_len, sizeof(r->in_buf) - r->in_len);
        if (n == 0)
            return TARREAD_WAIT;
        if (n == SHELL_IN_END)
            break;
        if (n < 0)
            return fail(r, "input failed");
        r->in_len += (size_t)n;
        r->arc_read += (size_t)n;
    }
    r->sniffed = true;
    r->gz = gzipped(r->in_buf, r->in_len);
    r->eof = r->in_len < 2;                 // a 0- or 1-byte input: the parser says what's wrong
    if (r->gz) {
        if (!heap_admits(unz_heap_sram() + TARREAD_KEEP) || !unz_init(&r->unz)) {
            r->gz = false;
            unz_end(&r->unz);
            return fail(r, "not enough memory for gzip");
        }
        r->in_pos = 0;                      // in_len stays: the bytes read wait for the decoder
    } else {
        r->cur = r->in_buf;
        r->cur_len = r->in_len;
        r->in_len = 0;
    }
    return TARREAD_MORE;
}

// The window: where the parser's bytes are.
static uint8_t *window(tarread_t *r) {
    return r->gz ? r->gz_buf : r->in_buf;
}

// More tar bytes into the window, behind what it holds: a read, or (gzipped) a decode.
static tarread_event_t refill(shell_t *sh, tarread_t *r) {
    if (!r->cur_len)
        r->cur = window(r);                 // (with bytes in it, it is there: `gather`)
    if (r->gz && (r->in_pos < r->in_len || unz_pending(&r->unz))) {
        const uint8_t *in = r->in_buf + r->in_pos;
        size_t left = r->in_len - r->in_pos, made;
        unz_result_t got = unz_feed(&r->unz, &in, &left, r->gz_buf + r->cur_len,
                                    sizeof(r->gz_buf) - r->cur_len, &made);
        if (got == UNZ_WAIT)
            return TARREAD_DECODING;
        bool ok = got == UNZ_OK;
        r->in_pos = r->in_len - left;
        r->cur_len += made;
        // (Not past the file's last bytes: they are written when they are here.)
        r->gather = ok && r->writing && r->cur_len < sizeof(r->gz_buf) &&
                    r->cur_len < r->tar.left;
        if (!ok && !r->cur_len)
            return fail(r, r->unz.error);
        return TARREAD_MORE;
    }
    if (r->gather && r->eof) {              // the archive's last bytes: no more will come
        r->gather = false;
        if (r->cur_len)
            return TARREAD_MORE;
    }
    if (r->eof) {
        if (r->gz && !unz_finish(&r->unz))
            return fail(r, r->unz.error);
        if (!r->draining && !tar_finish(&r->tar))
            return bad_header(r);
        return TARREAD_END;                 // one zero block and the end (GNU accepts it)
    }
    // Gzipped: into in_buf, for the decoder. Plain: into the window, behind what it holds.
    uint8_t *to = r->gz ? r->in_buf : r->in_buf + r->cur_len;
    size_t room = r->gz ? sizeof(r->in_buf) : sizeof(r->in_buf) - r->cur_len;
    size_t br;
    if (r->from_pipe) {
        if (!r->sniffed)
            return sniff(sh, r);
        int n = shell_read_in(sh, to, room);
        if (n == 0)
            return TARREAD_WAIT;            // nothing piped in yet: come back next pass
        if (n < 0 && n != SHELL_IN_END)     // SHELL_IN_FAILED
            return fail(r, "input failed");
        br = n > 0 ? (size_t)n : 0;
    } else {
        fs_err_t err = fs_read(&r->in, to, room, &br);
        if (err != FS_OK)
            return fail(r, fs_strerror(err));
    }
    r->arc_read += br;
    r->eof = br == 0;
    if (r->gz) {
        r->in_pos = 0;
        r->in_len = br;
    } else {                                // a file gives all that was asked for, a pipe may not
        r->cur_len += br;
        r->gather = r->writing && r->cur_len < sizeof(r->in_buf) && r->cur_len < r->tar.left;
    }
    return TARREAD_MORE;
}

tarread_event_t tarread_step(shell_t *sh, tarread_t *r) {
    if (r->draining)
        r->cur_len = 0;                     // what follows the end marker isn't read as tar
    if (r->align) {
        r->align = false;
        // A file's data begins, and not all of it is here: to the window's start, and more
        // behind. (Not after a decode error: what is here goes to the parser, then the error
        // is said.)
        if (r->writing && r->cur_len < r->tar.entry.size && r->cur != window(r) &&
            !(r->gz && r->unz.error)) {
            memmove(window(r), r->cur, r->cur_len);
            r->cur = window(r);
            r->gather = true;
        }
    }
    if (!r->cur_len || r->gather) {
        if (r->gz && r->unz.error && !r->cur_len)
            return fail(r, r->unz.error);
        return refill(sh, r);
    }
    switch (tar_feed(&r->tar, &r->cur, &r->cur_len)) {
    case TAR_MORE:
        return TARREAD_MORE;
    case TAR_HEADER:
        r->align = true;
        return TARREAD_ENTRY;
    case TAR_DATA:
        return TARREAD_DATA;
    case TAR_END:
        // What follows the end is ignored, but a gzipped archive is decoded to its trailer
        // first: corruption inflate can't see shows only in the CRC (#557, F061).
        if (!r->gz)
            return TARREAD_END;
        r->draining = true;
        r->cur_len = 0;
        return TARREAD_MORE;
    case TAR_ERROR:
        break;
    }
    return bad_header(r);
}

void tarread_pipe(tarread_t *r) {
    r->from_pipe = true;
    tar_init(&r->tar);
}

bool tarread_open(shell_t *sh, tarread_t *r, const char *cmd, const fs_cred_t *who,
                  const char *path, const char *shown) {
    fs_err_t err = fs_open(&r->in, who, path, FS_O_READ);
    size_t br = 0;
    r->opened = err == FS_OK;
    if (r->opened)
        err = fs_read(&r->in, r->in_buf, sizeof(r->in_buf), &br);
    if (err != FS_OK) {
        tarread_close(r);
        shell_eprintf(sh, "%s: %s: %s\n", cmd, shown, fs_strerror(err));
        return false;
    }
    r->gz = gzipped(r->in_buf, br);
    size_t need = unz_heap_sram();
    bool room = !r->gz || heap_admits(need + TARREAD_KEEP);
    size_t free_now = heap_free();
    if (r->gz && (!room || !unz_init(&r->unz))) {
        shell_eprintf(sh, "%s: not enough memory: gzip needs %u KB more and keeps %u KB free; "
                         "%u KB free\n", cmd, (unsigned)(need / 1024), TARREAD_KEEP / 1024,
                     (unsigned)(free_now / 1024));
        tarread_close(r);
        return false;
    }
    if (r->gz) {
        r->in_len = br;
    } else {
        r->cur = r->in_buf;
        r->cur_len = br;
    }
    r->eof = br == 0;
    r->arc_read = br;
    r->arc_size = fs_size(&r->in);
    tar_init(&r->tar);
    return true;
}

void tarread_close(tarread_t *r) {
    if (r->gz)
        unz_end(&r->unz);
    if (r->opened)
        fs_close(&r->in);
    r->gz = r->opened = false;
}
