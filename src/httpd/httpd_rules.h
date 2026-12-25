// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The rules file off the card (docs/design/httpd.md §8). It must be root's, and nobody else's to
// write; one that isn't, or that has an error, is refused whole.

#ifndef SOS_HTTPD_RULES_H
#define SOS_HTTPD_RULES_H

#include <stddef.h>

#include "httpd/httpd_conf.h"

typedef enum {
    HTTPD_RULES_READ,                   // *out is a block of HEAP_HTTP, the caller's
    HTTPD_RULES_NONE,                   // no such file: the defaults hold
    HTTPD_RULES_NO_CARD,                // not known
    HTTPD_RULES_LATER,                  // it couldn't be read now (why says): another try may
    HTTPD_RULES_BAD,                    // why says what is wrong, with the file and the line
} httpd_rules_t;

#define HTTPD_RULES_WHY_MAX 160
httpd_rules_t httpd_rules_read(httpd_conf_t **out, char why[HTTPD_RULES_WHY_MAX]);

#endif
