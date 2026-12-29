// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A message's file as text in memory (mail/mime_text.h), for the pager and for a quote.

#ifndef MAIL_APP_RENDER_H
#define MAIL_APP_RENDER_H

#include <stdbool.h>
#include <stddef.h>

typedef struct { char *b; size_t n, room, most; bool cut; } render_t;  // cut: the rest is missing

// `flags`: MIME_TEXT_*; `most`: about as many bytes are enough, 0 for all. NULL, or why not; what there is of it is the caller's to free either way (render_free()).
const char *render_message(int fd, unsigned flags, size_t most, render_t *to);
void render_free(render_t *t);

#endif
