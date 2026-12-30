// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/header.c with any bytes as a stored message's header (anyone can send mail). Checked:
// a field comes out NUL-terminated within its buffer, holds no CR or LF (unfolded), and has no
// blank at either end; the date parser takes anything.

#include <stdlib.h>
#include <string.h>

#include "proto/header.h"

#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const char *const names[] = {"Subject", "From", "Date", "To"};
    char out[64];
    for (size_t k = 0; k < 4; k++) {
        memset(out, 'X', sizeof(out));
        if (!mail_header_field((const char *)data, size, names[k], out, sizeof(out)))
            continue;
        size_t n = strnlen(out, sizeof(out));
        if (n >= sizeof(out) || memchr(out, '\r', n) || memchr(out, '\n', n))
            abort();
        if (n && (out[0] == ' ' || out[0] == '\t' || out[n - 1] == ' ' || out[n - 1] == '\t'))
            abort();
        int64_t t;
        (void)mail_date_parse(out, &t);
    }
    return 0;
}
