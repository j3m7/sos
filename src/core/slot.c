// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/slot.h"

#include <string.h>

#define UNIT 4096u

static uint32_t base_of(uint32_t atrans0) {
    return (atrans0 & 0xfffu) * UNIT;
}

slot_id_t slot_of(uint32_t atrans0) {
    switch (base_of(atrans0)) {
    case 0:
        return SLOT_NONE;
    case SLOT_A_OFFSET:
        return SLOT_A;
    case SLOT_B_OFFSET:
        return SLOT_B;
    default:
        return SLOT_OTHER;
    }
}

size_t slot_readable(uint32_t atrans0, size_t flash_bytes) {
    uint32_t base = base_of(atrans0);
    if (!base)
        return flash_bytes;
    size_t mapped = ((atrans0 >> 16) & 0x7ffu) * UNIT;
    size_t left = base < flash_bytes ? flash_bytes - base : 0;
    return mapped < left ? mapped : left;
}

static bool text_char(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c && strchr(".+-_/", c));
}

// Copied out a piece at a time, as an uncached read of flash costs the same for a byte as for a
// word. Each piece starts again `keep` bytes before the last one's end, so that a mark and the first
// character after it are seen whole.
bool slot_find_record(const uint8_t *image, size_t len, const char *mark, char *out, size_t cap) {
    uint8_t buf[256];
    size_t m = strlen(mark), keep = m;
    if (!m || m >= sizeof(buf) / 2)
        return false;
    for (size_t at = 0; at + m < len; at += sizeof(buf) - keep) {
        size_t n = len - at < sizeof(buf) ? len - at : sizeof(buf);
        memcpy(buf, image + at, n);
        for (size_t i = 0; i + m < n; i++) {
            if (buf[i] != (uint8_t)mark[0] || memcmp(buf + i, mark, m) || !text_char(buf[i + m]))
                continue;
            size_t from = at + i + m, k = 0;
            while (from + k < len && k + 1 < cap && text_char(image[from + k])) {
                out[k] = (char)image[from + k];
                k++;
            }
            if (k && from + k < len && !image[from + k]) {
                out[k] = '\0';
                return true;
            }
        }
    }
    return false;
}
