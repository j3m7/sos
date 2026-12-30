// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updrules.h"

#include <string.h>

static bool text_char(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c && strchr(".+-_/", c));
}

void updrules_find_start(updrules_find_t *f, const char *mark) {
    memset(f, 0, sizeof(*f));
    f->mark = mark;
}

// The mark is looked for all the time, also in what may be a record's text: '=' ends every mark and
// is no text, so at the end of a mark the text before it has failed.
static void one(updrules_find_t *f, uint8_t c) {
    if (f->reading) {
        if (!c && f->len) {
            f->text[f->len] = '\0';
            f->found = true;
            return;
        }
        if (text_char(c) && f->len + 1 < sizeof(f->text))
            f->text[f->len++] = (char)c;
        else
            f->reading = false;
    }
    if (c == (uint8_t)f->mark[f->matched])
        f->matched++;
    else if (f->matched == 3 && c == 'O')
        f->matched = 2;                 // "SOSO": the second S may begin the mark
    else
        f->matched = c == (uint8_t)f->mark[0];
    if (!f->mark[f->matched]) {
        f->reading = true;
        f->matched = f->len = 0;
    }
}

void updrules_find(updrules_find_t *f, const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len && !f->found; i++)
        one(f, buf[i]);
}

updrules_kind_t updrules_kind(const char *own, const updrules_find_t *theirs) {
    if (!theirs->found)
        return UPDRULES_KIND_NONE;
    const char *slash = strrchr(own, '/'), *end = strrchr(theirs->text, '/');
    if (!slash || !end || slash - own != end - theirs->text ||
        memcmp(own, theirs->text, (size_t)(slash - own)) != 0)
        return UPDRULES_KIND_OTHER;
    unsigned level = 0;
    const char *p = end + 1;
    for (; *p >= '0' && *p <= '9' && level < 1000; p++)
        level = level * 10 + (unsigned)(*p - '0');
    if (*p || p == end + 1)
        return UPDRULES_KIND_OTHER;
    return level >= UPDRULES_LEVEL ? UPDRULES_KIND_OK : UPDRULES_KIND_LEVEL;
}

updrules_key_t updrules_key(const updimg_t *img, bool secure_boot, const bootkey_otp_t *otp,
                            const uint8_t hash[BOOTKEY_HASH_LEN], bootkey_image_t running,
                            const uint8_t *own) {
    if (secure_boot) {
        int slot;
        if (!img->is_signed)
            return UPDRULES_KEY_UNSIGNED;
        if (!otp)
            return UPDRULES_KEY_UNKNOWN;
        return bootkey_compare(otp, hash, &slot) == BOOTKEY_MATCH ? UPDRULES_KEY_OK
                                                                  : UPDRULES_KEY_OTHER;
    }
    if (running == BOOTKEY_IMAGE_SIGNED) {
        if (!img->is_signed)
            return UPDRULES_KEY_UNSIGNED;
        return memcmp(own, img->pubkey, sizeof(img->pubkey)) == 0 ? UPDRULES_KEY_OK
                                                                  : UPDRULES_KEY_OTHER;
    }
    return running == BOOTKEY_IMAGE_UNSIGNED ? UPDRULES_KEY_NONE : UPDRULES_KEY_UNKNOWN;
}

const char *updrules_kind_text(updrules_kind_t kind) {
    return kind == UPDRULES_KIND_OTHER ? "it is for another board or carrier"
                                       : "it is for a Pico 2 W, or too old for this: use USB";
}

const char *updrules_key_text(updrules_key_t key) {
    return key == UPDRULES_KEY_UNSIGNED ? "it isn't signed, and this board's firmware is"
         : key == UPDRULES_KEY_OTHER ? "it is signed with a key this board doesn't accept"
                                     : "can't tell which key this board accepts";
}
