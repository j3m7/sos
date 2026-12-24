// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IPv4 addresses with a prefix, and the words around them, as the filter's rules (net/fw.h) and the
// routes (net/route.h) are typed and shown. Pure C, host tested with both. Addresses are numbers:
// 10.0.0.1 is 0x0a000001.

#ifndef SOS_PREFIX_H
#define SOS_PREFIX_H

#include <stdbool.h>
#include <stdint.h>

#define PREFIX_WORD     24u                 // room for the longest word that means anything
#define PREFIX_TEXT     20u                 // for "255.255.255.255/32"

static inline uint32_t prefix_mask(unsigned prefix) {       // 0 to 32
    return prefix ? UINT32_MAX << (32 - prefix) : 0;
}

static inline bool prefix_has(uint32_t net, unsigned prefix, uint32_t address) {
    return !((net ^ address) & prefix_mask(prefix));
}

// The next word of *text into out, *text moved past it. A longer one than there is room for comes
// out as "?", which means nothing. False at the end.
bool prefix_word(const char **text, char out[PREFIX_WORD]);

// A whole decimal number of at most max, up to `end`; -1 if it isn't one. No zeros before it: 010 is
// eight to some programs. after, unless NULL: past `end`.
long prefix_number(const char *s, char end, long max, const char **after);

// "10.0.0.0/8", or an address alone: /32. The bits past the prefix come out as 0.
bool prefix_parse(const char *s, uint32_t *net, uint8_t *prefix);
// And back; /32 is left out.
void prefix_text(uint32_t net, unsigned prefix, char out[PREFIX_TEXT]);

#endif
