// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `tls` command (moved from shell/shell.c, docs/design/build-features.md §4.1).

#include "tls/tls_cmd.h"

#include <string.h>

#if SOS_HAVE_FILES
#include "tls/certstore.h"
#define TLS_USAGE "usage: tls roots [approve | forget | add <host>[:port] [<root-url>]]\n"
#else
#include "tls/tls_roots.h"
#define TLS_USAGE "usage: tls roots\n"
#endif

// `tls roots [approve | forget | add ...]`: the TLS roots on the SD card (src/tls/certstore.c,
// src/tls/certadd.c). A build without a card has the built-in ones instead.
void tls_command(shell_t *sh, char *args) {
    if (args && !strncmp(args, "roots", 5) && (args[5] == ' ' || !args[5])) {
        char *rest = args + 5;
        while (*rest == ' ')
            rest++;
#if SOS_HAVE_FILES
        certstore_command(sh, *rest ? rest : NULL);
#else
        if (*rest) {
            shell_eprintf(sh, "tls roots: no card on this board: the built-in roots only\n");
            shell_job_failed(sh);
            return;
        }
        shell_printf(sh, "built-in: ");
        for (unsigned i = 0; i < tls_root_count; i++)
            shell_printf(sh, "%s%s", i ? ", " : "", tls_roots[i].name);
        shell_printf(sh, "\n");
#endif
    } else {
        shell_eprintf(sh, TLS_USAGE);
        shell_job_failed(sh);
    }
}

// The words Tab offers (shell.h).
#define END {0}
#define W(name) {name, NULL, 0}
const shell_word_t tls_words[] = {
#if SOS_HAVE_FILES
    {"roots", (const shell_word_t[]){{"approve", NULL, SHELL_ROOT | SHELL_SAVES},
                                     {"forget", NULL, SHELL_ROOT},
                                     {"add", NULL, SHELL_ROOT | SHELL_SAVES},
                                     END}, 0},
#else
    W("roots"),
#endif
    END};
#undef W
#undef END
