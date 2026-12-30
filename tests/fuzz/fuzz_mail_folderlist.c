// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/folderlist.c with any bytes as the saved folder list (the owner's shells can write
// it). Checked: a file that parses is made of lines that write back to exactly its bytes. The
// same bytes as a folder's name on the card: mail_folder_unmap() gives a name or "" as it says,
// and never writes past its room.

#include <stdlib.h>
#include <string.h>

#include "proto/folder.h"
#include "proto/folderlist.h"

#include "fuzz.h"

static mail_flist_item_t items[MAIL_FLIST_MAX];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const char *text = (const char *)data;
    bool more;
    int n = mail_flist_parse(text, size, items, &more);
    if (n < -1 || n > MAIL_FLIST_MAX)
        abort();
    size_t at = strlen(MAIL_FLIST_HEADER);
    for (int i = 0; i < n; i++) {
        char line[MAIL_FLIST_LINE_MAX];
        size_t k = mail_flist_line(line, items[i].attrs, items[i].delim, text + items[i].off,
                                   items[i].len);
        if (!k || k > size - at || memcmp(line, text + at, k))
            abort();
        at += k;
    }
    if (n >= 0 && (at + (more ? 2 : 0) != size || (more && memcmp(text + at, MAIL_FLIST_MORE, 2))))
        abort();

    char mapped[MAIL_FOLDER_MAX + 1], shown[MAIL_FOLDER_MAX + 1];
    size_t m = size < MAIL_FOLDER_MAX ? size : MAIL_FOLDER_MAX;
    if (m)
        memcpy(mapped, data, m);
    mapped[m] = '\0';
    size_t cap = 1 + (size ? data[size - 1] : 0);
    memset(shown, 0x55, sizeof(shown));
    bool ok = mail_folder_unmap(mapped, shown, cap);
    if (strlen(shown) >= cap || ok != (shown[0] != '\0'))
        abort();
    for (size_t i = cap; i < sizeof(shown); i++)
        if (shown[i] != 0x55)
            abort();
    return 0;
}
