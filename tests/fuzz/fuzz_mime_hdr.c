// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_hdr.c with any bytes as a header value (anyone can send mail). The first byte
// picks the output buffer's size, the rest is the value. Checked, for RFC 2047 decoding and
// each parameter: the output is NUL-terminated within its buffer, nothing is written past it,
// it is valid UTF-8 with no control character (not even a line break or a tab), no DEL and no
// C1 control. The token is printable lower-case ASCII. A save name, from the raw value and
// from a decoded filename, is one component path_remote_name_check() takes: no '/' or '\\', no
// leading dot or blank, at most MIME_SAVE_NAME_MAX bytes.

#include <stdlib.h>
#include <string.h>

#include "files/path.h"
#include "proto/mime.h"

#include "fuzz.h"

#define MUST(x) do { if (!(x)) abort(); } while (0)

#define CAP_MAX 300
#define GUARD   16

// Valid UTF-8 with nothing that isn't text on one line.
static void check_text(const char *s, size_t n) {
    const uint8_t *u = (const uint8_t *)s;
    for (size_t i = 0; i < n;) {
        uint8_t c = u[i];
        MUST(c >= 0x20 && c != 0x7f);
        size_t len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3
                   : (c & 0xf8) == 0xf0 ? 4 : 0;
        MUST(len && i + len <= n);
        for (size_t k = 1; k < len; k++)
            MUST((u[i + k] & 0xc0) == 0x80);
        MUST(!(c == 0xc2 && u[i + 1] < 0xa0));          // no C1 control
        i += len;
    }
}

static void check_out(const char *buf, size_t cap, size_t ret) {
    size_t n = strnlen(buf, cap);
    MUST(n < cap && n == ret);
    for (size_t i = cap; i < cap + GUARD; i++)
        MUST(buf[i] == 'X');
    check_text(buf, n);
}

static void check_save(const char *raw) {
    char name[MIME_SAVE_NAME_MAX + 1 + GUARD];
    memset(name, 'X', sizeof(name));
    mime_save_name(raw, "1.2", "text/plain", name);
    size_t n = strnlen(name, MIME_SAVE_NAME_MAX + 1);
    MUST(n >= 1 && n <= MIME_SAVE_NAME_MAX);
    for (size_t i = MIME_SAVE_NAME_MAX + 1; i < sizeof(name); i++)
        MUST(name[i] == 'X');
    MUST(path_remote_name_check(name) == NULL);
    MUST(!strchr(name, '/') && !strchr(name, '\\'));
    MUST(name[0] != '.' && name[0] != ' ');
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static char in[8448];
    static char out[CAP_MAX + GUARD];
    if (!size || size >= sizeof(in))
        return 0;
    size_t cap = 1 + (size_t)data[0] % CAP_MAX;
    memcpy(in, data + 1, size - 1);
    in[size - 1] = '\0';

    memset(out, 'X', sizeof(out));
    check_out(out, cap, mime_hdr_decode(in, out, cap));

    static const char *const names[] = {"charset", "filename", "name", "boundary", "title"};
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        memset(out, 'X', sizeof(out));
        if (mime_hdr_param(in, names[k], out, cap))
            check_out(out, cap, strlen(out));
        else
            MUST(out[0] == '\0');
        if (k == 1)
            check_save(out);
    }

    // The raw lookup: no safety promise, only its bounds and all-or-nothing.
    memset(out, 'X', sizeof(out));
    if (mime_hdr_param_raw(in, "boundary", out, cap))
        MUST(strnlen(out, cap) < cap);
    else
        MUST(out[0] == '\0');

    memset(out, 'X', sizeof(out));
    size_t n = mime_hdr_token(in, out, cap);
    MUST(n < cap && strnlen(out, cap) == n);
    for (size_t i = 0; i < n; i++)
        MUST(out[i] > ' ' && out[i] < 0x7f && !(out[i] >= 'A' && out[i] <= 'Z'));

    check_save(in);
    return 0;
}
