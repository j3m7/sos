// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/account.c: a mail account file as it may be found on a card (anyone with the card can
// write one; docs/design/email-sync.md §2). Input: [name length][name][the file...]. Checked:
//   - a file that parses has one spelling: formatting what was parsed gives back exactly the
//     input, so the associated data built from the parsed fields is what the file says;
//   - what parses passes mail_account_check(), and its associated data starts "v=3\nowner=..\nname=<name>"
//     (v=4 with STARTTLS)
//     and never holds a byte the file doesn't (no normalisation).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mail/account.h"

#include "fuzz.h"

static mail_account_t acct;
static char out[MAIL_ACCOUNT_FILE_MAX + 1], aad[MAIL_AAD_MAX + 1];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char name[MAIL_NAME_MAX + 2];
    uint16_t owner = (uint16_t)(fuzz_byte(&data, &size) << 8);
    owner = (uint16_t)(owner | fuzz_byte(&data, &size));
    size_t nl = fuzz_byte(&data, &size) % (MAIL_NAME_MAX + 2);
    if (nl > size)
        nl = size;
    memcpy(name, data, nl);
    name[nl] = '\0';
    data += nl;
    size -= nl;
    nl = strlen(name);                          // the name as a C string (a NUL ends it)
    if (mail_account_parse(owner, name, (const char *)data, size, &acct) != NULL)
        return 0;
    if (mail_account_check(&acct) != NULL || strcmp(acct.name, name) != 0)
        abort();
    size_t n = mail_account_format(&acct, out, sizeof(out));
    if (n != size || memcmp(out, data, size) != 0)
        abort();                                // one spelling
    size_t a = mail_account_aad(&acct, aad, sizeof(aad));
    char head[48];
    int hn = snprintf(head, sizeof(head), "v=%c\nowner=%u\nname=", acct.smtp_starttls ? '4' : '3',
                      (unsigned)owner);
    if (a == 0 || strncmp(aad, head, (size_t)hn) != 0 || strncmp(aad + hn, name, nl) != 0 ||
        acct.owner != owner)
        abort();
    // Every bound line other than name is in the file as it is.
    const char *host = strstr(aad, "\nhost=");
    if (!host || !memmem(data, size, host + 1, (size_t)(aad + a - (host + 1))))
        abort();
    return 0;
}
