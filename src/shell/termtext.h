// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Text from outside (an HTTP response, say) made safe to print on a terminal. Pure C, host
// tested.
//
// Printable ASCII, newline and tab pass. So does valid UTF-8 for U+00A0 and above, so accented
// and non-Latin text shows as itself. Everything that a terminal could act on becomes '.':
// C0 controls (ESC starts escape sequences), DEL, and the C1 controls, both as raw bytes
// 0x80-0x9F (0x9B is CSI on 8-bit terminals) and UTF-8-encoded (U+0080-U+009F). So do code
// points that would make the text on screen differ from its bytes: bidi controls (U+202E and
// the like), zero-width and other invisible characters, tag characters and the variation
// selectors supplement (see termtext_hidden()). Invalid UTF-8 becomes '.' too. CR is
// dropped, since the shell turns '\n' into CRLF itself.
//
// Input can come in pieces: a UTF-8 sequence split between calls is held until it's complete.

#ifndef SOS_TERMTEXT_H
#define SOS_TERMTEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t pend[4];        // an incomplete UTF-8 sequence carried over
    uint8_t n;              // bytes in pend
    uint8_t need;           // its total length
} termtext_t;

#define TERMTEXT_INIT {{0}, 0, 0}

// Filter len bytes into out, which must hold len + 3 bytes. Returns the number written.
size_t termtext_filter(termtext_t *t, const uint8_t *in, size_t len, char *out);

// End of the input: an incomplete sequence left over becomes '.'. out must hold 3 bytes.
// Returns the number written.
size_t termtext_flush(termtext_t *t, char *out);

// Somebody else's words (a name, a comment, a path) as part of a line of ours: the filter over the C string
// `in`, with line breaks and tabs as spaces, cut to at most `max` bytes at a character's end. `out` holds
// max + 1 and may be `in`: the result is never longer. For what a command says about others, also where the
// session itself passes every byte on (`ssh board ps`).
void termtext_line(char *out, size_t max, const char *in);

// termtext_line() for a text of any length, a piece at a time: the next piece of *in into out[size]
// (size >= 8), cut at a character's end, and *in moved past it. False at the end of the text.
bool termtext_piece(char *out, size_t size, const char **in);

// A code point the filter replaces even though it's valid UTF-8 (C1 controls, bidi controls,
// invisible characters; see termtext.c). For other programs that show text, like the editor.
bool termtext_hidden(uint32_t cp);

#endif
