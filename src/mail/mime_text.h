// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A stored message as text for reading (docs/design/email-mime.md §7): the header's main fields, the
// part to show (D3) decoded, and a list of the other parts. Pure C over mime.h, with no file, shell or
// SDK: the firmware's render job (mime_view.c) and the viewer that is a program (apps/mail) are both
// built from it. The caller reads the message, twice:
//
//   mime_text_init()
//   mime_text_scan()      the whole message, in pieces of any size
//   mime_text_start()     writes the header block; true: *pos to *end is the body to feed next
//   mime_text_body()      those bytes, in pieces of any size
//   mime_text_body_end()  after them (only if start said true)
//   mime_text_list()      the other parts
//
// The text goes to `out` as it comes, n >= 1 each time.

#ifndef SOS_MAIL_MIME_TEXT_H
#define SOS_MAIL_MIME_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/mime.h"

#define MIME_TEXT_PARTS_MAX 48      // parts kept for choosing and listing (the walker reports
                                    // up to 32 leaves, plus their containers)

// flags
#define MIME_TEXT_ONLY        1u    // the chosen text part only: no header block, no part list
#define MIME_TEXT_HEADER_ONLY 2u    // the message is only its header (over 1 MB): the header block
                                    // and a line saying so, no body

typedef struct mime_text mime_text_t;
size_t mime_text_size(void);        // the bytes a mime_text_t takes, aligned to 8
void mime_text_init(mime_text_t *t, unsigned flags, mime_sink_t out, void *arg);
void mime_text_scan(mime_text_t *t, const uint8_t *in, size_t n);
bool mime_text_start(mime_text_t *t, uint64_t *pos, uint64_t *end);
void mime_text_body(mime_text_t *t, const uint8_t *in, size_t n);
void mime_text_body_end(mime_text_t *t);
void mime_text_list(mime_text_t *t);
// Whether the message had text to show.
bool mime_text_wrote(const mime_text_t *t);

#endif
