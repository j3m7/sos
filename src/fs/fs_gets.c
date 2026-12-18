// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// fs_gets() (fs.h): f_gets() over the layer, giving the same lines f_gets() gives in SOS's
// FatFs build (its ffconf.h, until ext4.md §17, step 6: FF_USE_STRFUNC 1, no CR/LF conversion;
// FF_STRF_ENCODE 3, the file read as UTF-8; FF_LFN_UNICODE 2, the line given as UTF-8). Its code
// path in ff.c, step by step:
//   - Room: 4 bytes are kept back for the longest character and the terminator, and a new
//     character is read only while fewer than cap - 4 bytes are filled. A line of ASCII is cut
//     at cap - 4 bytes; one that ends with a long character can reach cap - 1.
//   - Each character is read as UTF-8 and written out again from its code point. A byte that
//     can't start a sequence (a continuation byte, 0xF8 and up) is dropped alone. A sequence
//     with a byte that isn't a continuation, or that decodes below 0x80, to a surrogate or past
//     U+10FFFF, is dropped whole, the bytes read for it included. An overlong sequence that
//     decodes to 0x80 or more comes out in its short form.
//   - The '\n' ends the line and is kept; '\r' is kept as any byte.
//   - The end of the file in the middle of a sequence ends the line there, without it.
// Unlike f_gets(), an error from fs_read() is returned (f_gets() takes it for the end), with the
// line read before it in buf; and a buffer too small to read anything is FS_INVAL rather than
// an empty line, which would look like the end of the file. The bytes come one fs_read() at a
// time, as f_gets() reads them: over FatFs each is a copy from the handle's sector buffer.

#include "fs/fs.h"

static size_t put_utf8(char *p, uint32_t dc) {
    if (dc < 0x80) {
        p[0] = (char)dc;
        return 1;
    }
    if (dc < 0x800) {
        p[0] = (char)(0xC0 | (dc >> 6 & 0x1F));
        p[1] = (char)(0x80 | (dc & 0x3F));
        return 2;
    }
    if (dc < 0x10000) {
        p[0] = (char)(0xE0 | (dc >> 12 & 0x0F));
        p[1] = (char)(0x80 | (dc >> 6 & 0x3F));
        p[2] = (char)(0x80 | (dc & 0x3F));
        return 3;
    }
    p[0] = (char)(0xF0 | (dc >> 18 & 0x07));
    p[1] = (char)(0x80 | (dc >> 12 & 0x3F));
    p[2] = (char)(0x80 | (dc >> 6 & 0x3F));
    p[3] = (char)(0x80 | (dc & 0x3F));
    return 4;
}

fs_err_t fs_gets(fs_file_t *f, char *buf, size_t cap, size_t *len) {
    *len = 0;
    if (cap < 5) {
        if (cap)
            buf[0] = 0;
        return FS_INVAL;
    }
    size_t room = cap - 4, nc = 0;
    fs_err_t err = FS_OK;
    while (nc < room) {
        uint8_t s[4];
        size_t got;
        err = fs_read(f, s, 1, &got);
        if (err != FS_OK || got != 1)
            break;
        uint32_t dc = s[0];
        if (dc >= 0x80) {
            // The same tests in the same order as ff.c: each masks dc, so a later one can't
            // match after an earlier one did.
            size_t ct = 0;
            if ((dc & 0xE0) == 0xC0) {
                dc &= 0x1F;
                ct = 1;
            }
            if ((dc & 0xF0) == 0xE0) {
                dc &= 0x0F;
                ct = 2;
            }
            if ((dc & 0xF8) == 0xF0) {
                dc &= 0x07;
                ct = 3;
            }
            if (ct == 0)
                continue;
            err = fs_read(f, s, ct, &got);
            if (err != FS_OK || got != ct)
                break;
            size_t i = 0;
            do {
                if ((s[i] & 0xC0) != 0x80)
                    break;
                dc = dc << 6 | (s[i] & 0x3F);
            } while (++i < ct);
            if (i != ct || dc < 0x80 || (dc >= 0xD800 && dc <= 0xDFFF) || dc >= 0x110000)
                continue;
        }
        nc += put_utf8(buf + nc, dc);
        if (dc == '\n')
            break;
    }
    buf[nc] = 0;
    *len = nc;
    return err;
}
